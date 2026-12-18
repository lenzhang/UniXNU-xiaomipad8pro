/* SPDX-License-Identifier: MIT */
// dm-43: Merged markScheduled regression — combines deferred IOSurface/drawable
// scheduling (once-only _scheduledMarked + dispatch_group_leave) with async wait
// selectors (__waitUntilScheduledAsync: / __waitUntilCompletedAsync:).
// Verifies across deferred, non-deferred, presentDrawable, pre-commit error,
// runtime error, externally-gated, and failed-promise runtime-park paths that:
//   1. every async waiter runs exactly once (never lost, never runs twice),
//   2. _scheduled dispatch_group is left exactly once (no double-leave trap),
//   3. deferred IOSurface / presentDrawable buffers invoke scheduled async
//      waiters only after PianoA830 submission/retirement and after scheduled
//      handlers in strict serial order.

namespace dm43Fixture {

using AsyncWaitFn = void (*)(id, SEL, MTLCommandBufferHandler);

static const SEL kSchedAsyncSel = sel_registerName("__waitUntilScheduledAsync:");
static const SEL kCompAsyncSel = sel_registerName("__waitUntilCompletedAsync:");

struct WorkerPause {
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t release = dispatch_semaphore_create(0);
};

id<MTLCommandBuffer> pauseWorker(id<MTLDevice> device, const std::shared_ptr<WorkerPause>& pause)
{
    id<MTLCommandQueue> holdQ = [device newCommandQueue];
    id<MTLCommandBuffer> holder = [holdQ commandBuffer];
    const size_t page = getpagesize();
    void* pages = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    require(pages != MAP_FAILED, "dm43 mmap worker pause");
    @autoreleasepool {
        auto buf = [device newBufferWithBytesNoCopy:pages length:page options:shared
            deallocator:^(void* addr, NSUInteger len) {
                dispatch_semaphore_signal(pause->entered);
                dispatch_semaphore_wait(pause->release, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
                munmap(addr, len);
            }];
        require(buf != nil, "dm43 noCopy worker pause");
        auto blit = [holder blitCommandEncoder];
        [blit fillBuffer:buf range:NSMakeRange(0, 64) value:0x55];
        [blit endEncoding];
    }
    [holder commit];
    require(dispatch_semaphore_wait(pause->entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "dm43 worker did not pause in holder deallocator");
    return holder;
}

id<MTLTexture> wrapSurface(id<MTLDevice> device, IOSurfaceRef surf, unsigned w, unsigned h)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:w height:h mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [device newTextureWithDescriptor:desc iosurface:surf plane:0];
    require(tex != nil, "dm43 wrap IOSurface texture");
    return tex;
}

void encodeDrawPass(id<MTLCommandBuffer> cb, id<MTLTexture> target,
                    id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vtx, unsigned step)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.3, double(step % 8u) / 8.0, 1.0);
    auto enc = [cb renderCommandEncoderWithDescriptor:pass];
    require(enc != nil, "dm43 render encoder");
    [enc setRenderPipelineState:pipeline];
    [enc setVertexBuffer:vtx offset:0 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
}

void encodeFailingPass(id<MTLCommandBuffer> cb, id<MTLTexture> target)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto enc = [cb renderCommandEncoderWithDescriptor:pass];
    require(enc != nil, "dm43 failing render encoder");
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
}

id<MTLDrawable> makeTestDrawable(const std::shared_ptr<std::atomic<unsigned>>& presented)
{
    static std::mutex hookMutex;
    static std::weak_ptr<std::atomic<unsigned>> activeCounter;
    {
        std::lock_guard lock(hookMutex);
        activeCounter = presented;
    }
    static Class cls = []() -> Class {
        Class c = objc_allocateClassPair(NSObject.class, "DM43Drawable", 0);
        require(c != Nil, "dm43 allocate drawable class");
        IMP presentImp = imp_implementationWithBlock(^(id) {
            std::shared_ptr<std::atomic<unsigned>> counter;
            {
                std::lock_guard lock(hookMutex);
                counter = activeCounter.lock();
            }
            if (counter)
                counter->fetch_add(1, std::memory_order_release);
        });
        require(class_addMethod(c, @selector(present), presentImp, "v@:"), "dm43 add present method");
        objc_registerClassPair(c);
        return c;
    }();
    return (id<MTLDrawable>)[cls new];
}

// Drain Direct's serial callbacks queue so any stray duplicate waiter would have run.
void flushSerialCallbacks(id<MTLCommandQueue> queue)
{
    dispatch_semaphore_t drained = dispatch_semaphore_create(0);
    id<MTLCommandBuffer> barrier = [queue commandBuffer];
    [barrier addScheduledHandler:^(id<MTLCommandBuffer>) {
        dispatch_semaphore_signal(drained);
    }];
    withinTwoSeconds(^{
        [barrier commit];
        [barrier waitUntilCompleted];
        require(dispatch_semaphore_wait(drained, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
                "dm43 callbacks barrier timed out");
    });
}

// 1. Deferred IOSurface render buffer without scheduled handlers (immediateWaiters path):
//    async scheduled waiters must NOT run while worker has not submitted, and when they
//    run they must observe all render passes submitted & retired and run exactly once.
void testDeferredImmediateWaitersAfterSubmit(id<MTLDevice> device, id<MTLCommandQueue> queue,
                                             id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vtx)
{
    const PixelSurface tile(64, 64, false);
    id<MTLTexture> tex = wrapSurface(device, tile.surface, 64, 64);

    @autoreleasepool {
        auto warm = [queue commandBuffer];
        encodeDrawPass(warm, tex, pipeline, vtx, 0);
        finish(warm);
    }

    constexpr unsigned kPasses = 6;
    auto pause = std::make_shared<WorkerPause>();
    id<MTLCommandBuffer> holder = pauseWorker(device, pause);

    const auto before = readStats();
    auto cb = [queue commandBuffer];
    for (unsigned p = 0; p < kPasses; ++p)
        encodeDrawPass(cb, tex, pipeline, vtx, p);

    auto schedCount1 = std::make_shared<std::atomic<unsigned>>(0);
    auto schedCount2 = std::make_shared<std::atomic<unsigned>>(0);
    auto compCount = std::make_shared<std::atomic<unsigned>>(0);
    auto sawRenders1 = std::make_shared<std::atomic<unsigned>>(0);
    auto sawRetired1 = std::make_shared<std::atomic<unsigned>>(0);
    auto sawStatus1 = std::make_shared<std::atomic<MTLCommandBufferStatus>>(MTLCommandBufferStatusNotEnqueued);
    auto sawCompStatus = std::make_shared<std::atomic<MTLCommandBufferStatus>>(MTLCommandBufferStatusNotEnqueued);
    dispatch_semaphore_t schedSem1 = dispatch_semaphore_create(0);
    dispatch_semaphore_t schedSem2 = dispatch_semaphore_create(0);
    dispatch_semaphore_t compSem = dispatch_semaphore_create(0);

    ((AsyncWaitFn)objc_msgSend)(cb, kSchedAsyncSel, ^(id<MTLCommandBuffer> b) {
        const auto snap = readStats();
        sawRenders1->store(snap.renders - before.renders, std::memory_order_release);
        sawRetired1->store(snap.retired - before.retired, std::memory_order_release);
        sawStatus1->store(b.status, std::memory_order_release);
        schedCount1->fetch_add(1, std::memory_order_acq_rel);
        dispatch_semaphore_signal(schedSem1);
    });
    ((AsyncWaitFn)objc_msgSend)(cb, kSchedAsyncSel, ^(id<MTLCommandBuffer> b) {
        (void)b;
        schedCount2->fetch_add(1, std::memory_order_acq_rel);
        dispatch_semaphore_signal(schedSem2);
    });
    ((AsyncWaitFn)objc_msgSend)(cb, kCompAsyncSel, ^(id<MTLCommandBuffer> b) {
        sawCompStatus->store(b.status, std::memory_order_release);
        compCount->fetch_add(1, std::memory_order_acq_rel);
        dispatch_semaphore_signal(compSem);
    });

    [cb commit];
    // While worker is still paused, nothing is submitted and no scheduled waiter may fire.
    usleep(20000);
    require(cb.status == MTLCommandBufferStatusCommitted &&
            schedCount1->load(std::memory_order_acquire) == 0 &&
            schedCount2->load(std::memory_order_acquire) == 0 &&
            compCount->load(std::memory_order_acquire) == 0,
            "dm43 deferred IOSurface buffer fired scheduled async waiter before worker submitted");

    dispatch_semaphore_signal(pause->release);
    const dispatch_time_t timeout = dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC);
    withinTwoSeconds(^{
        [cb waitUntilScheduled];
        [cb waitUntilCompleted];
        [holder waitUntilCompleted];
    });
    require(dispatch_semaphore_wait(schedSem1, timeout) == 0 &&
            dispatch_semaphore_wait(schedSem2, timeout) == 0 &&
            dispatch_semaphore_wait(compSem, timeout) == 0,
            "dm43 deferred immediate async waiters did not fire");

    flushSerialCallbacks(queue);
    require(sawRenders1->load() == kPasses && sawRetired1->load() == kPasses &&
            sawStatus1->load() >= MTLCommandBufferStatusScheduled,
            "dm43 deferred scheduled async waiter fired before all IOSurface renders retired");
    require(schedCount1->load() == 1 && schedCount2->load() == 1 && compCount->load() == 1 &&
            sawCompStatus->load() == MTLCommandBufferStatusCompleted,
            "dm43 deferred immediate async waiters did not run exactly once");

    // Late registration after completion runs immediately once without re-running prior waiters.
    auto lateCount = std::make_shared<std::atomic<unsigned>>(0);
    ((AsyncWaitFn)objc_msgSend)(cb, kSchedAsyncSel, ^(id<MTLCommandBuffer> b) {
        require(b == cb && b.status == MTLCommandBufferStatusCompleted, "dm43 late scheduled waiter status");
        lateCount->fetch_add(1, std::memory_order_acq_rel);
    });
    require(lateCount->load() == 1 && schedCount1->load() == 1 && schedCount2->load() == 1,
            "dm43 late scheduled async waiter misbehaved");

    // Repeated unpaused multi-pass check: even without an artificial pause, each
    // scheduled async waiter must observe all 8 IOSurface renders submitted & retired.
    constexpr unsigned kRepeatIters = 4;
    constexpr unsigned kRepeatPasses = 8;
    for (unsigned iter = 0; iter < kRepeatIters; ++iter) {
        const auto iterBefore = readStats();
        auto rcb = [queue commandBuffer];
        for (unsigned p = 0; p < kRepeatPasses; ++p)
            encodeDrawPass(rcb, tex, pipeline, vtx, iter * kRepeatPasses + p);
        auto rSchedCount = std::make_shared<std::atomic<unsigned>>(0);
        auto rSawRenders = std::make_shared<std::atomic<unsigned>>(0);
        auto rSawRetired = std::make_shared<std::atomic<unsigned>>(0);
        dispatch_semaphore_t rSem = dispatch_semaphore_create(0);
        ((AsyncWaitFn)objc_msgSend)(rcb, kSchedAsyncSel, ^(id<MTLCommandBuffer>) {
            const auto snap = readStats();
            rSawRenders->store(snap.renders - iterBefore.renders, std::memory_order_release);
            rSawRetired->store(snap.retired - iterBefore.retired, std::memory_order_release);
            rSchedCount->fetch_add(1, std::memory_order_acq_rel);
            dispatch_semaphore_signal(rSem);
        });
        withinTwoSeconds(^{
            [rcb commit];
            [rcb waitUntilScheduled];
            [rcb waitUntilCompleted];
            require(dispatch_semaphore_wait(rSem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
                    "dm43 repeat deferred scheduled async waiter timed out");
        });
        flushSerialCallbacks(queue);
        require(rSchedCount->load() == 1 &&
                rSawRenders->load() == kRepeatPasses && rSawRetired->load() == kRepeatPasses,
                "dm43 repeat deferred scheduled async waiter fired early or more than once");
    }
}

// 2. Deferred IOSurface buffer WITH scheduled + completed handlers:
//    verifies strict serial order (schedHandler -> schedAsync -> midRegSchedAsync ->
//    compHandler -> compAsync), all after GPU submit, each running exactly once.
void testDeferredWithHandlersOrdering(id<MTLDevice> device, id<MTLCommandQueue> queue,
                                      id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vtx)
{
    const PixelSurface tile(64, 64, false);
    id<MTLTexture> tex = wrapSurface(device, tile.surface, 64, 64);

    constexpr unsigned kPasses = 4;
    const auto before = readStats();
    auto cb = [queue commandBuffer];
    for (unsigned p = 0; p < kPasses; ++p)
        encodeDrawPass(cb, tex, pipeline, vtx, p);

    auto seq = std::make_shared<std::atomic<unsigned>>(0);
    auto schedAsyncCount = std::make_shared<std::atomic<unsigned>>(0);
    auto midSchedAsyncCount = std::make_shared<std::atomic<unsigned>>(0);
    auto compAsyncCount = std::make_shared<std::atomic<unsigned>>(0);
    auto rendersAtSchedAsync = std::make_shared<std::atomic<unsigned>>(0);
    dispatch_semaphore_t compAsyncSem = dispatch_semaphore_create(0);

    [cb addScheduledHandler:^(id<MTLCommandBuffer> b) {
        seq->store(seq->load() * 10 + 1);
        // Register a mid-flight scheduled async waiter while scheduled handlers run;
        // it must drain in @finally right after this handler, exactly once.
        ((AsyncWaitFn)objc_msgSend)(b, kSchedAsyncSel, ^(id<MTLCommandBuffer>) {
            seq->store(seq->load() * 10 + 3);
            midSchedAsyncCount->fetch_add(1, std::memory_order_acq_rel);
        });
    }];
    ((AsyncWaitFn)objc_msgSend)(cb, kSchedAsyncSel, ^(id<MTLCommandBuffer>) {
        rendersAtSchedAsync->store(readStats().renders - before.renders, std::memory_order_release);
        seq->store(seq->load() * 10 + 2);
        schedAsyncCount->fetch_add(1, std::memory_order_acq_rel);
    });
    [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
        seq->store(seq->load() * 10 + 4);
    }];
    ((AsyncWaitFn)objc_msgSend)(cb, kCompAsyncSel, ^(id<MTLCommandBuffer>) {
        seq->store(seq->load() * 10 + 5);
        compAsyncCount->fetch_add(1, std::memory_order_acq_rel);
        dispatch_semaphore_signal(compAsyncSem);
    });

    withinTwoSeconds(^{
        [cb commit];
        [cb waitUntilScheduled];
        [cb waitUntilCompleted];
        require(dispatch_semaphore_wait(compAsyncSem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
                "dm43 ordered completed async waiter timed out");
    });
    flushSerialCallbacks(queue);

    require(rendersAtSchedAsync->load() == kPasses,
            "dm43 deferred handler-path scheduled async waiter fired before GPU renders submitted");
    require(seq->load() == 12345 &&
            schedAsyncCount->load() == 1 && midSchedAsyncCount->load() == 1 && compAsyncCount->load() == 1,
            "dm43 deferred handler/async waiter order or count broken");
}

// 3. Non-deferred buffer (non-IOSurface blit): markScheduled runs in commit's worker
//    block AND again in finishExecutionAt:. Group must be left once and waiters run once.
void testNonDeferredDoubleMarkScheduledIsOnceOnly(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
    id<MTLBuffer> buf = [device newBufferWithLength:256 options:shared];
    require(buf != nil, "dm43 non-surface buffer");

    for (bool withHandler : {false, true}) {
        auto cb = [queue commandBuffer];
        auto blit = [cb blitCommandEncoder];
        [blit fillBuffer:buf range:NSMakeRange(0, 256) value:0x33];
        [blit endEncoding];

        auto schedHandlerCount = std::make_shared<std::atomic<unsigned>>(0);
        auto schedAsyncCount = std::make_shared<std::atomic<unsigned>>(0);
        auto compAsyncCount = std::make_shared<std::atomic<unsigned>>(0);
        dispatch_semaphore_t schedSem = dispatch_semaphore_create(0);
        dispatch_semaphore_t compSem = dispatch_semaphore_create(0);

        if (withHandler) {
            [cb addScheduledHandler:^(id<MTLCommandBuffer>) {
                schedHandlerCount->fetch_add(1, std::memory_order_acq_rel);
            }];
        }
        ((AsyncWaitFn)objc_msgSend)(cb, kSchedAsyncSel, ^(id<MTLCommandBuffer>) {
            schedAsyncCount->fetch_add(1, std::memory_order_acq_rel);
            dispatch_semaphore_signal(schedSem);
        });
        ((AsyncWaitFn)objc_msgSend)(cb, kCompAsyncSel, ^(id<MTLCommandBuffer>) {
            compAsyncCount->fetch_add(1, std::memory_order_acq_rel);
            dispatch_semaphore_signal(compSem);
        });

        withinTwoSeconds(^{
            [cb commit];
            [cb waitUntilScheduled];
            [cb waitUntilCompleted];
            require(dispatch_semaphore_wait(schedSem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0 &&
                    dispatch_semaphore_wait(compSem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
                    "dm43 non-deferred async waiter timed out");
        });
        flushSerialCallbacks(queue);
        require(schedHandlerCount->load() == (withHandler ? 1u : 0u) &&
                schedAsyncCount->load() == 1 && compAsyncCount->load() == 1 &&
                cb.status == MTLCommandBufferStatusCompleted,
                "dm43 non-deferred double markScheduled fired handler/waiter more than once");
    }
}

// 4. presentDrawable: on a non-IOSurface target defers scheduled until submit and
//    fires async scheduled waiter once after renders retire.
void testPresentDrawableAsyncWaiterAfterSubmit(id<MTLDevice> device, id<MTLCommandQueue> queue,
                                               id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vtx)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:64 height:64 mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [device newTextureWithDescriptor:desc];
    require(target != nil, "dm43 private target for presentDrawable");

    auto presented = std::make_shared<std::atomic<unsigned>>(0);
    id<MTLDrawable> drawable = makeTestDrawable(presented);

    const auto before = readStats();
    auto cb = [queue commandBuffer];
    for (unsigned p = 0; p < 4; ++p)
        encodeDrawPass(cb, target, pipeline, vtx, p);
    [cb presentDrawable:drawable];

    auto schedCount = std::make_shared<std::atomic<unsigned>>(0);
    auto sawRenders = std::make_shared<std::atomic<unsigned>>(0);
    auto sawRetired = std::make_shared<std::atomic<unsigned>>(0);
    dispatch_semaphore_t schedSem = dispatch_semaphore_create(0);
    ((AsyncWaitFn)objc_msgSend)(cb, kSchedAsyncSel, ^(id<MTLCommandBuffer>) {
        const auto snap = readStats();
        sawRenders->store(snap.renders - before.renders, std::memory_order_release);
        sawRetired->store(snap.retired - before.retired, std::memory_order_release);
        schedCount->fetch_add(1, std::memory_order_acq_rel);
        dispatch_semaphore_signal(schedSem);
    });

    withinTwoSeconds(^{
        [cb commit];
        [cb waitUntilScheduled];
        [cb waitUntilCompleted];
        require(dispatch_semaphore_wait(schedSem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
                "dm43 presentDrawable scheduled async waiter timed out");
    });
    flushSerialCallbacks(queue);
    require(sawRenders->load() == 4 && sawRetired->load() == 4 && schedCount->load() == 1,
            "dm43 presentDrawable scheduled async waiter ran early or more than once");
}

// 5. Error / refused paths:
//    (a) Pre-commit refusal on an IOSurface-writing buffer (open encoder at commit ->
//        _accepted=false, deferScheduled=false, markScheduled called twice).
//    (b) Runtime failure on a deferred IOSurface-writing buffer (deferScheduled=true,
//        fails during runTasksFrom:0, markScheduled called from finishExecutionAt:).
//    In both cases, no waiter may be lost, none may run twice, and group is left once.
void testErrorAndRefusedPathsRunWaitersOnce(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
    const PixelSurface tile(64, 64, false);
    id<MTLTexture> tex = wrapSurface(device, tile.surface, 64, 64);

    // (a) Pre-commit error/refusal (open encoder left un-ended at commit).
    for (bool withHandler : {false, true}) {
        auto cb = [queue commandBuffer];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = tex;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "dm43 open render encoder");
        // Intentionally omit [enc endEncoding] so commit refuses the buffer.

        auto schedCount = std::make_shared<std::atomic<unsigned>>(0);
        auto compCount = std::make_shared<std::atomic<unsigned>>(0);
        auto compStatus = std::make_shared<std::atomic<MTLCommandBufferStatus>>(MTLCommandBufferStatusNotEnqueued);
        dispatch_semaphore_t schedSem = dispatch_semaphore_create(0);
        dispatch_semaphore_t compSem = dispatch_semaphore_create(0);

        if (withHandler) {
            [cb addScheduledHandler:^(id<MTLCommandBuffer>) {}];
        }
        ((AsyncWaitFn)objc_msgSend)(cb, kSchedAsyncSel, ^(id<MTLCommandBuffer>) {
            schedCount->fetch_add(1, std::memory_order_acq_rel);
            dispatch_semaphore_signal(schedSem);
        });
        ((AsyncWaitFn)objc_msgSend)(cb, kCompAsyncSel, ^(id<MTLCommandBuffer> b) {
            compStatus->store(b.status, std::memory_order_release);
            compCount->fetch_add(1, std::memory_order_acq_rel);
            dispatch_semaphore_signal(compSem);
        });

        withinTwoSeconds(^{
            [cb commit];
            [cb waitUntilScheduled];
            [cb waitUntilCompleted];
            require(dispatch_semaphore_wait(schedSem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0 &&
                    dispatch_semaphore_wait(compSem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
                    "dm43 pre-commit refused buffer dropped async waiter");
        });
        flushSerialCallbacks(queue);
        require(schedCount->load() == 1 && compCount->load() == 1 &&
                compStatus->load() == MTLCommandBufferStatusError && cb.error != nil,
                "dm43 pre-commit refused buffer async waiter count or status wrong");
    }

    // (b) Runtime failure on a deferred IOSurface buffer.
    for (bool withHandler : {false, true}) {
        auto cb = [queue commandBuffer];
        encodeFailingPass(cb, tex);

        auto schedCount = std::make_shared<std::atomic<unsigned>>(0);
        auto compCount = std::make_shared<std::atomic<unsigned>>(0);
        auto compStatus = std::make_shared<std::atomic<MTLCommandBufferStatus>>(MTLCommandBufferStatusNotEnqueued);
        dispatch_semaphore_t schedSem = dispatch_semaphore_create(0);
        dispatch_semaphore_t compSem = dispatch_semaphore_create(0);

        if (withHandler) {
            [cb addScheduledHandler:^(id<MTLCommandBuffer>) {}];
        }
        ((AsyncWaitFn)objc_msgSend)(cb, kSchedAsyncSel, ^(id<MTLCommandBuffer>) {
            schedCount->fetch_add(1, std::memory_order_acq_rel);
            dispatch_semaphore_signal(schedSem);
        });
        ((AsyncWaitFn)objc_msgSend)(cb, kCompAsyncSel, ^(id<MTLCommandBuffer> b) {
            compStatus->store(b.status, std::memory_order_release);
            compCount->fetch_add(1, std::memory_order_acq_rel);
            dispatch_semaphore_signal(compSem);
        });

        withinTwoSeconds(^{
            [cb commit];
            [cb waitUntilScheduled];
            [cb waitUntilCompleted];
            require(dispatch_semaphore_wait(schedSem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0 &&
                    dispatch_semaphore_wait(compSem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
                    "dm43 runtime-failed deferred buffer dropped async waiter");
        });
        flushSerialCallbacks(queue);
        require(schedCount->load() == 1 && compCount->load() == 1 &&
                compStatus->load() == MTLCommandBufferStatusError && cb.error != nil,
                "dm43 runtime-failed deferred buffer async waiter count or status wrong");
    }
}

// 6. Externally-gated IOSurface buffer (markScheduled invoked on worker entry, before
//    runtime park, and in finishExecutionAt:): async scheduled waiter must wake before
//    the gate opens, run exactly once across all three markScheduled sites, and group
//    must be left once.
void testExternallyGatedAsyncWaitersRunOnce(id<MTLDevice> device, id<MTLCommandQueue> queue,
                                            id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vtx)
{
    const PixelSurface tile(64, 64, false);
    id<MTLTexture> tex = wrapSurface(device, tile.surface, 64, 64);

    auto gate = [device newSharedEvent];
    auto gated = [queue commandBuffer];
    [gated encodeWaitForEvent:gate value:1];
    encodeDrawPass(gated, tex, pipeline, vtx, 0);

    auto schedCount = std::make_shared<std::atomic<unsigned>>(0);
    auto compCount = std::make_shared<std::atomic<unsigned>>(0);
    dispatch_semaphore_t schedSem = dispatch_semaphore_create(0);
    dispatch_semaphore_t compSem = dispatch_semaphore_create(0);

    ((AsyncWaitFn)objc_msgSend)(gated, kSchedAsyncSel, ^(id<MTLCommandBuffer>) {
        schedCount->fetch_add(1, std::memory_order_acq_rel);
        dispatch_semaphore_signal(schedSem);
    });
    ((AsyncWaitFn)objc_msgSend)(gated, kCompAsyncSel, ^(id<MTLCommandBuffer>) {
        compCount->fetch_add(1, std::memory_order_acq_rel);
        dispatch_semaphore_signal(compSem);
    });

    withinTwoSeconds(^{
        [gated commit];
        [gated waitUntilScheduled];
        require(dispatch_semaphore_wait(schedSem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
                "dm43 externally-gated scheduled async waiter stalled before gate signaled");
        require(compCount->load(std::memory_order_acquire) == 0,
                "dm43 externally-gated completed async waiter fired before gate signaled");
        gate.signaledValue = 1;
        [gated waitUntilCompleted];
        require(dispatch_semaphore_wait(compSem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
                "dm43 externally-gated completed async waiter timed out");
    });
    flushSerialCallbacks(queue);
    require(schedCount->load() == 1 && compCount->load() == 1 &&
            gated.status == MTLCommandBufferStatusCompleted,
            "dm43 externally-gated async waiters ran wrong number of times");
}

// 7. Failed-promise runtime park on a deferred IOSurface buffer (markScheduled invoked
//    before parking in runTasksFrom:, then again in finishExecutionAt:): scheduled async
//    waiter must wake while parked, run exactly once, and group must be left once.
void testFailedPromiseRuntimeParkAsyncWaitersRunOnce(id<MTLDevice> device,
                                                     id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vtx)
{
    id<MTLCommandQueue> q1 = [device newCommandQueue];
    id<MTLCommandQueue> q2 = [device newCommandQueue];
    const PixelSurface tile(64, 64, false);
    id<MTLTexture> tex = wrapSurface(device, tile.surface, 64, 64);

    auto ev = [device newSharedEvent];
    auto pause = std::make_shared<WorkerPause>();
    id<MTLCommandBuffer> holder = pauseWorker(device, pause);

    auto b1 = [q1 commandBuffer];
    encodeFailingPass(b1, tex);
    [b1 encodeSignalEvent:ev value:1];
    [b1 commit];

    auto b2 = [q2 commandBuffer];
    [b2 encodeWaitForEvent:ev value:1];
    encodeDrawPass(b2, tex, pipeline, vtx, 0);

    auto schedCount = std::make_shared<std::atomic<unsigned>>(0);
    auto compCount = std::make_shared<std::atomic<unsigned>>(0);
    dispatch_semaphore_t schedSem = dispatch_semaphore_create(0);
    dispatch_semaphore_t compSem = dispatch_semaphore_create(0);

    ((AsyncWaitFn)objc_msgSend)(b2, kSchedAsyncSel, ^(id<MTLCommandBuffer>) {
        schedCount->fetch_add(1, std::memory_order_acq_rel);
        dispatch_semaphore_signal(schedSem);
    });
    ((AsyncWaitFn)objc_msgSend)(b2, kCompAsyncSel, ^(id<MTLCommandBuffer>) {
        compCount->fetch_add(1, std::memory_order_acq_rel);
        dispatch_semaphore_signal(compSem);
    });
    [b2 commit];

    const auto before = readStats();
    dispatch_semaphore_signal(pause->release);

    withinTwoSeconds(^{
        [b1 waitUntilCompleted];
        [b2 waitUntilScheduled];
        require(dispatch_semaphore_wait(schedSem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
                "dm43 failed-promise runtime-parked scheduled async waiter stalled");
        require(compCount->load(std::memory_order_acquire) == 0,
                "dm43 failed-promise runtime-parked completed async waiter fired before event signaled");
        ev.signaledValue = 1;
        [b2 waitUntilCompleted];
        require(dispatch_semaphore_wait(compSem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
                "dm43 failed-promise runtime-parked completed async waiter timed out");
        [holder waitUntilCompleted];
    });
    flushSerialCallbacks(q2);
    require(b1.status == MTLCommandBufferStatusError &&
            b2.status == MTLCommandBufferStatusCompleted && !b2.error &&
            schedCount->load() == 1 && compCount->load() == 1 &&
            readStats().renders == before.renders + 1,
            "dm43 failed-promise runtime-park async waiters ran wrong number of times");
}

} // namespace dm43Fixture

static void dm43(id<MTLDevice> device, char** argv)
{
    auto graphics = library(device, argv[2]);
    auto pipeline = renderPipeline(device, graphics, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto vtx = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto queue = [device newCommandQueue];
    require(pipeline && vtx && queue, "dm43 setup");

    dm43Fixture::testDeferredImmediateWaitersAfterSubmit(device, queue, pipeline, vtx);
    dm43Fixture::testDeferredWithHandlersOrdering(device, queue, pipeline, vtx);
    dm43Fixture::testNonDeferredDoubleMarkScheduledIsOnceOnly(device, queue);
    dm43Fixture::testPresentDrawableAsyncWaiterAfterSubmit(device, queue, pipeline, vtx);
    dm43Fixture::testErrorAndRefusedPathsRunWaitersOnce(device, queue);
    dm43Fixture::testExternallyGatedAsyncWaitersRunOnce(device, queue, pipeline, vtx);
    dm43Fixture::testFailedPromiseRuntimeParkAsyncWaitersRunOnce(device, pipeline, vtx);
    puts("dm-43: merged markScheduled runs async waiters once, leaves _scheduled once, and schedules IOSurface/drawable buffers only after submit");
}
