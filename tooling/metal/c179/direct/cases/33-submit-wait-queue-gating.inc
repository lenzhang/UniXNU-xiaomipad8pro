/* SPDX-License-Identifier: MIT */
// dm-33: P1-2 regression — dead enqueue holes must not taint a queue, a
// Submission must store only its own external-wait state (not inherited
// gatedAhead), and the queue's running-gated state must clear as soon as the
// running buffer clears its external waits so later ungated buffers still wait
// in commitAndWaitUntilSubmitted (keeping row f fixed on a busy queue).

namespace dm33Fixture {

// Cross-process-style MTLSharedEvent (distinct from NAMDirectSharedEvent so
// Direct takes the non-NAMDirectSharedEvent cross-process wait/notify path).
struct ForeignListener {
    uint64_t target;
    dispatch_queue_t queue;
    MTLSharedEventNotificationBlock block;
};

struct ForeignEventState {
    std::mutex mutex;
    uint64_t value = 0;
    std::vector<ForeignListener> listeners;
};

struct ForeignEventRegistry {
    std::mutex mutex;
    std::vector<std::pair<const void*, ForeignEventState*>> states;
};

ForeignEventRegistry& foreignRegistry()
{
    static auto* reg = new ForeignEventRegistry();
    return *reg;
}

ForeignEventState* foreignState(id obj)
{
    auto& reg = foreignRegistry();
    std::lock_guard lock(reg.mutex);
    const void* key = (__bridge const void*)obj;
    for (const auto& [k, v] : reg.states)
        if (k == key)
            return v;
    auto* st = new ForeignEventState();
    reg.states.emplace_back(key, st);
    return st;
}

id<MTLSharedEvent> makeForeignSharedEvent()
{
    static Class cls = []() -> Class {
        Class c = objc_allocateClassPair(NSObject.class, "DM33ForeignSharedEvent", 0);
        require(c != Nil, "dm33 allocate foreign shared event class");
        IMP getVal = imp_implementationWithBlock(^uint64_t(id self) {
            auto* st = foreignState(self);
            std::lock_guard lock(st->mutex);
            return st->value;
        });
        IMP setVal = imp_implementationWithBlock(^(id self, uint64_t value) {
            auto* st = foreignState(self);
            std::vector<ForeignListener> fire;
            {
                std::lock_guard lock(st->mutex);
                if (value <= st->value)
                    return;
                st->value = value;
                std::vector<ForeignListener> keep;
                for (auto& item : st->listeners) {
                    if (item.target <= value)
                        fire.push_back(std::move(item));
                    else
                        keep.push_back(std::move(item));
                }
                st->listeners = std::move(keep);
            }
            for (auto& item : fire) {
                auto cb = item.block;
                dispatch_async(item.queue, ^{ cb((id<MTLSharedEvent>)self, value); });
            }
        });
        IMP notify = imp_implementationWithBlock(^(id self, MTLSharedEventListener* listener,
                                                   uint64_t value, MTLSharedEventNotificationBlock block) {
            if (!block)
                return;
            auto* st = foreignState(self);
            dispatch_queue_t queue = listener.dispatchQueue ?: dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
            std::lock_guard lock(st->mutex);
            if (st->value >= value) {
                const uint64_t reached = st->value;
                MTLSharedEventNotificationBlock cb = [block copy];
                dispatch_async(queue, ^{ cb((id<MTLSharedEvent>)self, reached); });
            } else {
                st->listeners.push_back({value, queue, [block copy]});
            }
        });
        IMP nilDevice = imp_implementationWithBlock(^id(id) { return nil; });
        class_addMethod(c, @selector(signaledValue), getVal, "Q@:");
        class_addMethod(c, @selector(setSignaledValue:), setVal, "v@:Q");
        class_addMethod(c, @selector(notifyListener:atValue:block:), notify, "v@:@Q@?");
        class_addMethod(c, @selector(device), nilDevice, "@@:");
        objc_registerClassPair(c);
        return c;
    }();
    return [cls new];
}

struct WorkerGate {
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t release = dispatch_semaphore_create(0);
};

void encodeDeallocatorGate(id<MTLDevice> device, id<MTLCommandBuffer> cb, std::shared_ptr<WorkerGate> gate)
{
    const size_t page = getpagesize();
    void* pages = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    require(pages != MAP_FAILED, "dm33 mmap gate buffer");
    @autoreleasepool {
        auto buf = [device newBufferWithBytesNoCopy:pages length:page options:shared
            deallocator:^(void* addr, NSUInteger len) {
                dispatch_semaphore_signal(gate->entered);
                dispatch_semaphore_wait(gate->release, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
                munmap(addr, len);
            }];
        require(buf != nil, "dm33 create noCopy gate buffer");
        auto blit = [cb blitCommandEncoder];
        [blit fillBuffer:buf range:NSMakeRange(0, 64) value:0x5a];
        [blit endEncoding];
    }
}

id<MTLTexture> makeRenderTarget(id<MTLDevice> device)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:16 height:16 mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> tex = [device newTextureWithDescriptor:desc];
    require(tex != nil, "dm33 create render target");
    return tex;
}

void encodeRenderPass(id<MTLCommandBuffer> cb, id<MTLTexture> target)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto enc = [cb renderCommandEncoderWithDescriptor:pass];
    [enc endEncoding];
}

struct AsyncSubmitWait {
    std::thread thread;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    std::atomic<bool> returned{false};
    std::atomic<BOOL> accepted{NO};
    std::atomic<unsigned> rendersAtReturn{0};
    std::atomic<MTLCommandBufferStatus> statusAtReturn{MTLCommandBufferStatusNotEnqueued};

    ~AsyncSubmitWait()
    {
        // An assertion can unwind while the worker's bounded gate is still active.
        if (thread.joinable())
            thread.join();
    }

    void start(id<MTLCommandBuffer> cb)
    {
        thread = std::thread([this, cb] {
            @autoreleasepool {
                const BOOL ok = submitToFIFO(cb);
                rendersAtReturn.store(readStats().renders, std::memory_order_release);
                statusAtReturn.store(cb.status, std::memory_order_release);
                accepted.store(ok, std::memory_order_release);
                returned.store(true, std::memory_order_release);
                dispatch_semaphore_signal(done);
            }
        });
    }

    bool waitBriefly(int ms) const
    {
        return dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, int64_t(ms) * NSEC_PER_MSEC)) == 0;
    }

    void joinAndCheck(unsigned expectedRenders, const char* context)
    {
        const bool finished = waitBriefly(2000);
        if (thread.joinable())
            thread.join();
        require(finished, context);
        require(accepted.load(std::memory_order_acquire) &&
                rendersAtReturn.load(std::memory_order_acquire) >= expectedRenders &&
                // Returns at submission (dm-117): the render count above is the evidence; the status may still
                // be Committed (a joined follower, or Scheduled deferred for a surface write) but is never an error.
                statusAtReturn.load(std::memory_order_acquire) >= MTLCommandBufferStatusCommitted &&
                statusAtReturn.load(std::memory_order_acquire) != MTLCommandBufferStatusError,
                context);
    }
};

void testDeadEnqueueHole(id<MTLDevice> device, id<MTLTexture> target)
{
    id<MTLCommandQueue> holdQ = [device newCommandQueue];
    id<MTLCommandQueue> q = [device newCommandQueue];

    auto holdGate = std::make_shared<WorkerGate>();
    id<MTLCommandBuffer> holder = [holdQ commandBuffer];
    encodeDeallocatorGate(device, holder, holdGate);
    [holder commit];
    require(dispatch_semaphore_wait(holdGate->entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "dm33 holdQ did not pause worker for dead-hole test");

    // Enqueue and abandon a buffer so its weak Submission entry becomes nil.
    @autoreleasepool {
        id<MTLCommandBuffer> deadHole = [q commandBuffer];
        [deadHole enqueue];
    }

    const unsigned rendersBefore = readStats().renders;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    encodeRenderPass(cb, target);

    AsyncSubmitWait waiter;
    waiter.start(cb);
    const bool returnedEarly = waiter.waitBriefly(60);
    dispatch_semaphore_signal(holdGate->release);
    if (returnedEarly) {
        if (waiter.thread.joinable())
            waiter.thread.join();
        [holder waitUntilCompleted];
        [cb waitUntilCompleted];
        require(false, "dm33 dead enqueue hole caused commitAndWaitUntilSubmitted to return before submission");
    }
    waiter.joinAndCheck(rendersBefore + 1, "dm33 buffer after dead enqueue hole did not wait for render submission");
    [holder waitUntilCompleted];
    [cb waitUntilCompleted];
    require(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "dm33 dead-hole follower failed");
}

void testOutOfOrderEnqueueCommit(id<MTLDevice> device, id<MTLTexture> target)
{
    id<MTLCommandQueue> q = [device newCommandQueue];

    auto b0Gate = std::make_shared<WorkerGate>();
    id<MTLCommandBuffer> b0 = [q commandBuffer];
    [b0 enqueue];
    encodeDeallocatorGate(device, b0, b0Gate);

    auto b1Gate = std::make_shared<WorkerGate>();
    id<MTLCommandBuffer> b1 = [q commandBuffer];
    encodeDeallocatorGate(device, b1, b1Gate);
    // Commit b1 while b0 is still an uncommitted enqueue hole ahead of it.
    [b1 commit];

    // Now commit b0 out of order. b0 runs and pauses in its deallocator while b1 stays pending.
    [b0 commit];
    require(dispatch_semaphore_wait(b0Gate->entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "dm33 out-of-order b0 did not start");

    const unsigned rendersBeforeB2 = readStats().renders;
    id<MTLCommandBuffer> b2 = [q commandBuffer];
    encodeRenderPass(b2, target);
    AsyncSubmitWait waitB2;
    waitB2.start(b2);
    const bool b2Early = waitB2.waitBriefly(60);
    dispatch_semaphore_signal(b0Gate->release);
    if (b2Early) {
        dispatch_semaphore_signal(b1Gate->release);
        if (waitB2.thread.joinable())
            waitB2.thread.join();
        [b0 waitUntilCompleted];
        [b1 waitUntilCompleted];
        [b2 waitUntilCompleted];
        require(false, "dm33 b2 returned early behind out-of-order b0/b1 (b1 inherited gatedAhead)");
    }

    // b0 finished; b1 is now running and paused in its deallocator.
    require(dispatch_semaphore_wait(b1Gate->entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "dm33 out-of-order b1 did not start");
    if (waitB2.returned.load(std::memory_order_acquire)) {
        std::fprintf(stderr, "dm33 b2 returned while b1 held: renders %u -> %u, status %lu, accepted %d\n",
                rendersBeforeB2, waitB2.rendersAtReturn.load(),
                static_cast<unsigned long>(waitB2.statusAtReturn.load()), int(waitB2.accepted.load()));
        require(false, "dm33 b2 returned before b1 finished");
    }

    const unsigned rendersBeforeB3 = readStats().renders;
    id<MTLCommandBuffer> b3 = [q commandBuffer];
    encodeRenderPass(b3, target);
    AsyncSubmitWait waitB3;
    waitB3.start(b3);
    const bool b3Early = waitB3.waitBriefly(60);
    dispatch_semaphore_signal(b1Gate->release);
    if (b3Early) {
        if (waitB3.thread.joinable())
            waitB3.thread.join();
        if (waitB2.thread.joinable())
            waitB2.thread.join();
        [b0 waitUntilCompleted];
        [b1 waitUntilCompleted];
        [b2 waitUntilCompleted];
        [b3 waitUntilCompleted];
        require(false, "dm33 b3 returned early while out-of-order follower b1 was running");
    }

    waitB2.joinAndCheck(rendersBeforeB2 + 1, "dm33 b2 did not wait for its render submission");
    // Adjacent render-only buffers can share a job. The submission checks
    // above and below both require that their render passes reached the kernel.
    waitB3.joinAndCheck(rendersBeforeB3 + 1, "dm33 b3 did not wait for the joined b2 and b3 render submission");
    [b0 waitUntilCompleted];
    [b1 waitUntilCompleted];
    [b2 waitUntilCompleted];
    [b3 waitUntilCompleted];
    require(b0.status == MTLCommandBufferStatusCompleted && b1.status == MTLCommandBufferStatusCompleted &&
            b2.status == MTLCommandBufferStatusCompleted && b3.status == MTLCommandBufferStatusCompleted,
            "dm33 out-of-order sequence did not complete cleanly");
}

void testTransientCrossProcessEvent(id<MTLDevice> device, id<MTLTexture> target)
{
    id<MTLCommandQueue> q = [device newCommandQueue];
    id<MTLSharedEvent> extEv1 = makeForeignSharedEvent();
    id<MTLSharedEvent> extEv2 = makeForeignSharedEvent();

    auto b1Gate = std::make_shared<WorkerGate>();
    id<MTLCommandBuffer> b1 = [q commandBuffer];
    [b1 encodeWaitForEvent:extEv1 value:1];
    encodeRenderPass(b1, target);
    [b1 encodeWaitForEvent:extEv2 value:1];
    encodeDeallocatorGate(device, b1, b1Gate);
    [b1 commit];

    // Drain an independent queue so worker has parked b1 on extEv1.
    finish([[device newCommandQueue] commandBuffer]);
    require(b1.status == MTLCommandBufferStatusScheduled, "dm33 b1 did not park on extEv1");

    // While extEv1 is closed, a follower committed via commitAndWaitUntilSubmitted must NOT deadlock.
    auto b2Gate = std::make_shared<WorkerGate>();
    id<MTLCommandBuffer> b2 = [q commandBuffer];
    encodeDeallocatorGate(device, b2, b2Gate);
    const auto tClosed1 = std::chrono::steady_clock::now();
    require(submitToFIFO(b2), "dm33 b2 while extEv1 closed rejected");
    require(std::chrono::steady_clock::now() - tClosed1 < std::chrono::milliseconds(200),
            "dm33 b2 blocked while b1 was parked on closed extEv1");

    // Open extEv1 while extEv2 is STILL closed: b1 must remain running-gated!
    extEv1.signaledValue = 1;
    finish([[device newCommandQueue] commandBuffer]);
    id<MTLCommandBuffer> bMid = [q commandBuffer];
    const auto tClosed2 = std::chrono::steady_clock::now();
    require(submitToFIFO(bMid), "dm33 bMid while extEv2 closed rejected");
    require(std::chrono::steady_clock::now() - tClosed2 < std::chrono::milliseconds(200),
            "dm33 bMid blocked while b1 still had pending extEv2 wait");

    // Now open extEv2: b1 finishes all external waits, clears running-gated, and pauses in b1Gate.
    extEv2.signaledValue = 1;
    require(dispatch_semaphore_wait(b1Gate->entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "dm33 b1 did not resume past extEv2");

    // Commit ungated b3 while b1 is STILL running after its gate opened (and b2/bMid are pending).
    const unsigned rendersBeforeB3 = readStats().renders;
    id<MTLCommandBuffer> b3 = [q commandBuffer];
    encodeRenderPass(b3, target);
    AsyncSubmitWait waitB3;
    waitB3.start(b3);
    const bool b3Early = waitB3.waitBriefly(60);
    dispatch_semaphore_signal(b1Gate->release);
    if (b3Early) {
        dispatch_semaphore_signal(b2Gate->release);
        if (waitB3.thread.joinable())
            waitB3.thread.join();
        [b1 waitUntilCompleted];
        [b2 waitUntilCompleted];
        [bMid waitUntilCompleted];
        [b3 waitUntilCompleted];
        require(false, "dm33 b3 returned early after transient cross-process event opened (sticky running-gated taint)");
    }

    // Wait for b2 (which was queued while b1 was parked) to start running and pause in b2Gate.
    require(dispatch_semaphore_wait(b2Gate->entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "dm33 b2 did not start after b1");
    require(!waitB3.returned.load(std::memory_order_acquire),
            "dm33 b3 returned before b2 finished");

    // Commit ungated b4 while b2 is running: b2 must not have inherited sticky taint.
    const unsigned rendersBeforeB4 = readStats().renders;
    id<MTLCommandBuffer> b4 = [q commandBuffer];
    encodeRenderPass(b4, target);
    AsyncSubmitWait waitB4;
    waitB4.start(b4);
    const bool b4Early = waitB4.waitBriefly(60);
    dispatch_semaphore_signal(b2Gate->release);
    if (b4Early) {
        if (waitB4.thread.joinable())
            waitB4.thread.join();
        if (waitB3.thread.joinable())
            waitB3.thread.join();
        [b1 waitUntilCompleted];
        [b2 waitUntilCompleted];
        [bMid waitUntilCompleted];
        [b3 waitUntilCompleted];
        [b4 waitUntilCompleted];
        require(false, "dm33 b4 returned early while b2 was running (sticky Submission taint)");
    }

    waitB3.joinAndCheck(rendersBeforeB3 + 1, "dm33 b3 did not wait for its render pass submission");
    waitB4.joinAndCheck(rendersBeforeB4 + 1, "dm33 b4 did not wait for the joined b3 and b4 render submission");
    [b1 waitUntilCompleted];
    [b2 waitUntilCompleted];
    [bMid waitUntilCompleted];
    [b3 waitUntilCompleted];
    [b4 waitUntilCompleted];
    require(b1.status == MTLCommandBufferStatusCompleted && b2.status == MTLCommandBufferStatusCompleted &&
            bMid.status == MTLCommandBufferStatusCompleted && b3.status == MTLCommandBufferStatusCompleted &&
            b4.status == MTLCommandBufferStatusCompleted,
            "dm33 transient cross-process event sequence did not complete cleanly");
}

} // namespace dm33Fixture

static void dm33(id<MTLDevice> device, char** argv)
{
    (void)argv;
    id<MTLTexture> target = dm33Fixture::makeRenderTarget(device);
    dm33Fixture::testDeadEnqueueHole(device, target);
    dm33Fixture::testOutOfOrderEnqueueCommit(device, target);
    dm33Fixture::testTransientCrossProcessEvent(device, target);
    puts("dm-33: dead hole, out-of-order enqueue/commit, and opened external wait did not taint queue gating");
}
