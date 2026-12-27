/* SPDX-License-Identifier: MIT */

@interface NAMRetireTestDrawable : NAMTestDrawable
@property(nonatomic, copy) dispatch_block_t onPresent;
@end
@implementation NAMRetireTestDrawable
- (void)present { self.onPresent(); }
@end

@interface NAMRetireTestLifetime : NSObject
@property(nonatomic, copy) dispatch_block_t onDealloc;
@end
@implementation NAMRetireTestLifetime
- (void)dealloc { _onDealloc(); }
@end

namespace {

BOOL submitToFIFO(id command);

// Park the actual encode worker. The pipelined fixture enters without a GPU drain.
struct HostEncodeGate {
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t release = dispatch_semaphore_create(0);
};

void encodeHostTask(id<MTLCommandBuffer> command, dispatch_block_t task, bool render = false)
{
    require(((BOOL (*)(id, SEL))objc_msgSend)(command, sel_registerName("beginEncoder")), "begin worker gate");
    if (!render) {
        ((void (*)(id, SEL, dispatch_block_t))objc_msgSend)(command, sel_registerName("endEncoder:"), task);
        return;
    }
    // endRenderEncoder:link: (the pass merge) takes a const std::shared_ptr<DirectRenderLink>&: here a pointer to an empty one,
    // a task with no render link.
    const std::shared_ptr<const void> unlinked;
    ((void (*)(id, SEL, dispatch_block_t, const void*))objc_msgSend)(command, sel_registerName("endRenderEncoder:link:"), task,
                                                                   &unlinked);
}

void encodeHostWorkerGate(id<MTLCommandBuffer> command, const HostEncodeGate& gate, bool pipelined = false)
{
    auto entered = gate.entered;
    auto release = gate.release;
    encodeHostTask(command, ^{
        dispatch_semaphore_signal(entered);
        dispatch_semaphore_wait(release, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
    }, pipelined);
}

id<MTLCommandBuffer> pauseHostEncodeWorker(id<MTLDevice> device, const HostEncodeGate& gate, bool pipelined = false)
{
    auto command = [[device newCommandQueue] commandBuffer];
    encodeHostWorkerGate(command, gate, pipelined);
    [command commit];
    require(dispatch_semaphore_wait(gate.entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "park the encode worker inside a render task");
    return command;
}

void retireWorkerPoolCase(id<MTLDevice> device)
{
    auto cb = [[device newCommandQueue] commandBuffer];
    auto draining = dispatch_semaphore_create(0);
    auto release = dispatch_semaphore_create(0);
    auto completed = dispatch_semaphore_create(0);
    encodeHostTask(cb, ^{
        NAMRetireTestLifetime* object = [NAMRetireTestLifetime new];
        object.onDealloc = ^{
            dispatch_semaphore_signal(draining);
            dispatch_semaphore_wait(release, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
        };
        CFAutorelease(CFBridgingRetain(object));
    });
    [cb addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(completed); }];
    [cb commit];
    require(!dispatch_semaphore_wait(draining, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)),
            "worker pool reached the autoreleased owner");
    const bool pending = cb.status == MTLCommandBufferStatusScheduled &&
                         dispatch_semaphore_wait(completed, DISPATCH_TIME_NOW) != 0;
    dispatch_semaphore_signal(release);
    require(pending, "not-submitted command completed before the worker pool drained");
    [cb waitUntilCompleted];
    require(!dispatch_semaphore_wait(completed, DISPATCH_TIME_NOW), "command completed after draining its worker pool");
}

void retireScheduledOrderCase(id<MTLDevice> device)
{
    const auto freeze = symbol<decltype(&dmHoldNextFence)>("dmHoldNextFence");
    const auto wait = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    const auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    require(freeze(), "hold the surface writer's fence");
    std::shared_ptr<void> releaseOnExit(nullptr, [=](void*) { release(); });
    auto queue = [device newCommandQueue];
    PixelSurface surface(32, 32, false);
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:32 height:32 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget;
    auto texture = [device newTextureWithDescriptor:desc iosurface:surface.surface plane:0];
    auto first = [queue commandBuffer];
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    [[first renderCommandEncoderWithDescriptor:pass] endEncoding];
    auto order = std::make_shared<std::atomic<unsigned>>(0);
    const auto writerScheduled = dispatch_semaphore_create(0);
    [first addScheduledHandler:^(id<MTLCommandBuffer>) {
        *order = *order * 10 + 1;
        dispatch_semaphore_signal(writerScheduled);
    }];
    const auto before = readStats();
    // An IOSurface writer is scheduled at its submission, while its fence is held (s92, 131c602e3): the
    // kernel then holds every CPU IOSurfaceLock of the surface until the writer retired
    // (NativeAdrenoSurfaceSync, modelled by the host's IOSurfaceLock).
    require(submitToFIFO(first) && wait() &&
            dispatch_semaphore_wait(writerScheduled, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0 &&
            first.status == MTLCommandBufferStatusScheduled && *order == 1,
            "an import writer is scheduled at its submission while its fence is held");
    auto locked = dispatch_group_create();
    __block bool lockedAfterRetire = false;
    const IOSurfaceRef ref = surface.surface;
    dispatch_group_async(locked, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        if (IOSurfaceLock(ref, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
            lockedAfterRetire = first.status == MTLCommandBufferStatusCompleted || readStats().retired > before.retired;
            IOSurfaceUnlock(ref, kIOSurfaceLockReadOnly, nullptr);
        }
    });
    require(dispatch_group_wait(locked, dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_MSEC)) != 0 &&
            readStats().surfaceLockWaits == before.surfaceLockWaits + 1,
            "a CPU lock of the surface waits for the scheduled writer");

    auto follower = [queue commandBuffer];
    HostEncodeGate gate;
    encodeHostWorkerGate(follower, gate, true);
    [follower addScheduledHandler:^(id<MTLCommandBuffer>) { *order = *order * 10 + 2; }];
    [follower commit];
    require(!dispatch_semaphore_wait(gate.entered, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)),
            "same-queue follower can encode before the writer retires");
    // The writer's scheduled point is behind it, so the parked follower may report Scheduled already; its
    // scheduled handler still runs after the writer's, and it cannot complete while it encodes.
    const unsigned seen = *order;
    const bool followerHeld = follower.status >= MTLCommandBufferStatusCommitted &&
                              follower.status < MTLCommandBufferStatusCompleted && (seen == 1 || seen == 12);
    const bool surfaceHeld = IOSurfaceIsInUse(surface.surface) && dispatch_group_wait(locked, DISPATCH_TIME_NOW) != 0;
    release();
    dispatch_semaphore_signal(gate.release);
    [follower waitUntilCompleted];
    [first waitUntilCompleted];
    require(followerHeld, "the encoding follower is neither scheduled ahead of the writer nor complete");
    require(surfaceHeld, "the surface stays in use and its CPU lock waits while the writer's fence is held");
    require(*order == 12 && first.status == MTLCommandBufferStatusCompleted, "same-queue scheduled points stay in order");
    require(dispatch_group_wait(locked, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0 && lockedAfterRetire,
            "the CPU lock is granted once the writer retired");
    require(!IOSurfaceIsInUse(surface.surface), "the retired writer releases the surface");
}

unsigned long long retirementMetric(void* plugin, std::string_view field)
{
    auto readSchedule = reinterpret_cast<int (*)(unsigned, char*, size_t)>(dlsym(plugin, "piano_direct_schedule_stats"));
    require(readSchedule != nullptr, "read retirement metrics");
    unsigned long long total = 0;
    for (unsigned cohort = 0; cohort < 4; ++cohort) {
        char row[2048];
        const int bytes = readSchedule(cohort, row, sizeof(row));
        require(bytes > 0 && size_t(bytes) < sizeof(row), "complete retirement metrics");
        auto where = std::string_view(row).find(field);
        require(where != std::string_view::npos, "retirement metric is present");
        total += std::strtoull(row + where + field.size(), nullptr, 10);
    }
    return total;
}

void renderRetirementCase(id<MTLDevice> device, void* plugin, std::string_view scenario)
{
    const bool blocked = scenario == "retire-event-worker";
    const bool reset = scenario == "retire-event-recovery";
    const bool close = scenario == "retire-event-close";
    const bool unsupported = scenario == "retire-event-unsupported";
    const bool interrupted = scenario == "retire-event-interrupted";
    const bool failed = reset || close || unsupported;
    auto freeze = symbol<decltype(&dmHoldNextFence)>("dmHoldNextFence");
    auto wait = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    auto releaseWaiting = symbol<decltype(&piano_phase3_host_release_waiting_fence)>(
        "piano_phase3_host_release_waiting_fence");
    const auto metric = [plugin](std::string_view field) { return retirementMetric(plugin, field); };
    std::shared_ptr<void> releaseOnExit(nullptr, [=](void*) { release(); });

    auto firstQueue = [device newCommandQueue];
    auto secondQueue = [device newCommandQueue];
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:32 height:32 mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:desc];
    require(target && firstQueue && secondQueue, "make retirement render target and queues");
    auto completed = dispatch_semaphore_create(0);
    auto presented = dispatch_semaphore_create(0);
    auto scheduled = dispatch_semaphore_create(0);
    struct Order {
        std::atomic<unsigned> completed{0}, presented{0};
        std::atomic<unsigned> scheduled[2]{};   // by queue: each has its own scheduled handlers
    };
    auto order = std::make_shared<Order>();
    const auto issue = [&](id<MTLCommandQueue> queue, unsigned sequence) {
        auto cb = [queue commandBuffer];
        const auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
        auto drawable = [NAMRetireTestDrawable new];
        drawable.onPresent = ^{
            order->presented = order->presented * 10 + sequence;
            dispatch_semaphore_signal(presented);
        };
        [cb presentDrawable:drawable];
        [cb addScheduledHandler:^(id<MTLCommandBuffer>) {
            auto& heard = order->scheduled[sequence == 2];
            heard = heard * 10 + sequence;
            dispatch_semaphore_signal(scheduled);
        }];
        [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
            order->completed = order->completed * 10 + sequence;
            dispatch_semaphore_signal(completed);
        }];
        require(submitToFIFO(cb), "hand retirement fixture to the kernel");
        return cb;
    };
    const unsigned count = blocked || reset || close ? 3 : 1;
    auto* commands = [NSMutableArray<id<MTLCommandBuffer>> array];
    for (unsigned n = 1; n <= count; ++n)
        [commands addObject:issue(n == 2 ? secondQueue : firstQueue, n)];
    require(wait() && readStats().retired == 0 && order->completed == 0 && order->presented == 0,
            "wait armed while GPU work, completion and presentation are held");

    HostEncodeGate gate;
    auto resume = gate.release;
    std::shared_ptr<void> resumeOnExit(nullptr, [=](void*) { dispatch_semaphore_signal(resume); });
    id<MTLCommandBuffer> workerGate = blocked ? pauseHostEncodeWorker(device, gate, true) : nil;

    if (interrupted || unsupported) {
        auto interrupt = symbol<decltype(&piano_phase3_host_interrupt_fence_wait)>("piano_phase3_host_interrupt_fence_wait");
        require(interrupt(unsupported ? kIOReturnUnsupported : kIOReturnTimeout), "interrupt the active fence wait");
        if (interrupted) {
            require(wait(), "the interrupted fence has a new active waiter");
            // Hold across more than two of the old 16 ms timer intervals.
            std::this_thread::sleep_for(std::chrono::milliseconds(35));
            const auto stats = readStats();
            require(stats.waits == 2 && stats.retireWaiters == 1 && !stats.retirePolls,
                    "interrupted wait re-entered the real fence without timer polls");
        }
    }
    const auto began = std::chrono::steady_clock::now();
    if (reset) {
        require(symbol<decltype(&dmNotifyVmLoss)>("dmNotifyVmLoss")() &&
                symbol<decltype(&dmReviveVm)>("dmReviveVm")(), "recover with retirement events pending");
    } else if (close) {
        require(IOServiceClose(hostConnection) == kIOReturnSuccess, "close the watched client");
    } else if (!unsupported) {
        require(releaseWaiting(), "deliver the fence event to a blocked waiter");
    }
    const auto take = [&](dispatch_semaphore_t signal, const char* failure) {
        require(dispatch_semaphore_wait(signal, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) == 0, failure);
    };
    for (unsigned i = 0; i < count; ++i) {
        take(scheduled, "scheduled handlers ran promptly");
        take(completed, "completed handlers ran promptly");
        if (!failed)
            take(presented, "drawable present ran promptly");
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - began).count();
    require(order->completed == (count == 1 ? 1u : 123u) && order->scheduled[0] == (count == 1 ? 1u : 13u) &&
            order->scheduled[1] == (count == 1 ? 0u : 2u),
            "completed handlers preserve issue order across two queues, scheduled ones within each");
    for (id<MTLCommandBuffer> cb in commands)
        require(cb.status == (failed ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted),
                "exact fence outcome reaches each command");
    require(order->presented == (failed ? 0u : order->completed.load()),
            "drawable presentation is ordered and successful-fence only");

    if (blocked) {
        require(workerGate.status < MTLCommandBufferStatusCompleted, "completion ran before the worker resumed");
        resumeOnExit.reset();
        finish(workerGate);
    }
    if (reset) {
        require(metric(" retire_event_to_retire_us=") != 0, "blocking wait reports the discarded fence");
        require(freeze(), "arm a fresh fence after recovery");
        auto next = issue(firstQueue, 4);
        require(releaseWaiting(), "recovered client still receives events");
        take(completed, "post-reset completion ran");
        take(presented, "post-reset drawable was presented");
        require(next.status == MTLCommandBufferStatusCompleted && order->presented == 4,
                "discarded drawables stayed unpublished across recovery");
    }
    if (close) {
        require(!readStats().retireWaiters && readStats().closes == 1, "closed client released its event waiter");
    } else if (unsupported) {
        require(readStats().waits == 1 && !readStats().retirePolls && !readStats().retired,
                "unsupported WaitFence fails with the unverified fence still pending");
    } else if (!reset) {
        require(readStats().retireWakeups && metric(" retire_event_to_retire_us="), "blocking wait observed the fence event");
    }
    require(!metric(" retirement_stalls="), "no full command deadline expired");
    require(metric(" retire_executor_queue_age_us=") >= count, "executor hand-off age sampled");
    printf("%.*s: GPU event/recovery release to all expected host callbacks and presents %lld us\n",
           int(scenario.size()), scenario.data(), static_cast<long long>(elapsed));
}

} // namespace
