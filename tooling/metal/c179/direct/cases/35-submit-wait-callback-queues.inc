/* SPDX-License-Identifier: MIT */
// dm-35: P1-5 regression — commitAndWaitUntilSubmitted must not wait on
// gDirectDeviceState->callbacks, any per-queue _completionQueue, or
// gDirectDeviceState->presentation (nor worker), preventing 60 s AB-BA
// deadlocks and serial callback/presentation stalls while preserving waiting
// for ordinary caller threads.

namespace dm35Fixture {

struct WorkerGate {
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t release = dispatch_semaphore_create(0);
};

id<MTLCommandBuffer> pauseWorker(id<MTLDevice> device, const std::shared_ptr<WorkerGate>& gate)
{
    id<MTLCommandQueue> holdQ = [device newCommandQueue];
    id<MTLCommandBuffer> holder = [holdQ commandBuffer];
    const size_t page = getpagesize();
    void* pages = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    require(pages != MAP_FAILED, "dm35 mmap worker gate");
    @autoreleasepool {
        auto buf = [device newBufferWithBytesNoCopy:pages length:page options:shared
            deallocator:^(void* addr, NSUInteger len) {
                dispatch_semaphore_signal(gate->entered);
                dispatch_semaphore_wait(gate->release, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
                munmap(addr, len);
            }];
        require(buf != nil, "dm35 noCopy worker gate");
        auto blit = [holder blitCommandEncoder];
        [blit fillBuffer:buf range:NSMakeRange(0, 64) value:0x77];
        [blit endEncoding];
    }
    [holder commit];
    require(dispatch_semaphore_wait(gate->entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "dm35 worker did not pause in holder deallocator");
    return holder;
}

id<MTLTexture> makeRenderTarget(id<MTLDevice> device)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:16 height:16 mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> tex = [device newTextureWithDescriptor:desc];
    require(tex != nil, "dm35 create render target");
    return tex;
}

void encodeRenderPass(id<MTLCommandBuffer> cb, id<MTLTexture> target)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
}

void testCallbacksQueueDoesNotStall(id<MTLDevice> device, id<MTLTexture> target)
{
    id<MTLCommandQueue> q0 = [device newCommandQueue];
    id<MTLCommandQueue> q1 = [device newCommandQueue];

    dispatch_semaphore_t h0Entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t proceedH0 = dispatch_semaphore_create(0);
    dispatch_semaphore_t h1Ran = dispatch_semaphore_create(0);
    __block BOOL accepted = NO;
    __block id<MTLCommandBuffer> nested = nil;

    id<MTLCommandBuffer> cb0 = [q0 commandBuffer];
    [cb0 addCompletedHandler:^(id<MTLCommandBuffer>) {
        dispatch_semaphore_signal(h0Entered);
        dispatch_semaphore_wait(proceedH0, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
        id<MTLCommandBuffer> cb2 = [q1 commandBuffer];
        encodeRenderPass(cb2, target);
        nested = cb2;
        accepted = submitToFIFO(cb2);
    }];
    // Second handler on the same serial callbacks queue verifies no head-of-line stall.
    [cb0 addCompletedHandler:^(id<MTLCommandBuffer>) {
        dispatch_semaphore_signal(h1Ran);
    }];
    [cb0 commit];
    require(dispatch_semaphore_wait(h0Entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "dm35 callbacks H0 did not start");

    auto workerGate = std::make_shared<WorkerGate>();
    id<MTLCommandBuffer> holder = pauseWorker(device, workerGate);

    dispatch_semaphore_signal(proceedH0);
    const bool unstalled =
        dispatch_semaphore_wait(h1Ran, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC)) == 0;
    dispatch_semaphore_signal(workerGate->release);

    boundedWait(^{
        [holder waitUntilCompleted];
        [cb0 waitUntilCompleted];
        if (nested)
            [nested waitUntilCompleted];
    }, "dm35 callbacks fixture buffers did not complete");

    require(unstalled && accepted && nested && nested.status == MTLCommandBufferStatusCompleted && !nested.error,
            "dm35 completion handler calling commitAndWaitUntilSubmitted stalled the callbacks queue");
}

void testCustomCompletionQueueDoesNotStall(id<MTLDevice> device, id<MTLTexture> target)
{
    id<MTLCommandQueue> qCustom = [device newCommandQueue];
    dispatch_queue_t customQueue = dispatch_queue_create("direct.test.dm35.completion", DISPATCH_QUEUE_SERIAL);
    ((void (*)(id, SEL, dispatch_queue_t))objc_msgSend)(qCustom, sel_registerName("setCompletionQueue:"), customQueue);
    id<MTLCommandQueue> qOther = [device newCommandQueue];

    dispatch_semaphore_t h0Entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t proceedH0 = dispatch_semaphore_create(0);
    dispatch_semaphore_t h1Ran = dispatch_semaphore_create(0);
    __block BOOL sameAccepted = NO, otherAccepted = NO;
    __block id<MTLCommandBuffer> cbSame = nil, cbOther = nil;

    id<MTLCommandBuffer> cb0 = [qCustom commandBuffer];
    [cb0 addCompletedHandler:^(id<MTLCommandBuffer>) {
        dispatch_semaphore_signal(h0Entered);
        dispatch_semaphore_wait(proceedH0, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
        id<MTLCommandBuffer> same = [qCustom commandBuffer];
        encodeRenderPass(same, target);
        cbSame = same;
        sameAccepted = submitToFIFO(same);

        // Cross-queue commit from customQueue onto a queue using default callbacks.
        id<MTLCommandBuffer> other = [qOther commandBuffer];
        encodeRenderPass(other, target);
        cbOther = other;
        otherAccepted = submitToFIFO(other);
    }];
    [cb0 addCompletedHandler:^(id<MTLCommandBuffer>) {
        dispatch_semaphore_signal(h1Ran);
    }];
    [cb0 commit];
    require(dispatch_semaphore_wait(h0Entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "dm35 custom completion queue H0 did not start");

    auto workerGate = std::make_shared<WorkerGate>();
    id<MTLCommandBuffer> holder = pauseWorker(device, workerGate);

    dispatch_semaphore_signal(proceedH0);
    const bool unstalled =
        dispatch_semaphore_wait(h1Ran, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC)) == 0;
    dispatch_semaphore_signal(workerGate->release);

    boundedWait(^{
        [holder waitUntilCompleted];
        [cb0 waitUntilCompleted];
        if (cbSame)
            [cbSame waitUntilCompleted];
        if (cbOther)
            [cbOther waitUntilCompleted];
    }, "dm35 custom completion queue fixture did not complete");

    require(unstalled && sameAccepted && otherAccepted &&
            cbSame && cbSame.status == MTLCommandBufferStatusCompleted && !cbSame.error &&
            cbOther && cbOther.status == MTLCommandBufferStatusCompleted && !cbOther.error,
            "dm35 custom per-queue completion queue stalled in commitAndWaitUntilSubmitted");
}

struct DrawableHook {
    std::mutex mutex;
    void (^onPresent)(void) = nil;
};

DrawableHook& drawableHook()
{
    static auto* hook = new DrawableHook();
    return *hook;
}

id<MTLDrawable> makeTestDrawable(void (^onPresent)(void))
{
    static Class cls = []() -> Class {
        Class c = objc_allocateClassPair(NSObject.class, "DM35Drawable", 0);
        require(c != Nil, "dm35 allocate test drawable class");
        IMP presentImp = imp_implementationWithBlock(^(id) {
            void (^cb)(void) = nil;
            {
                auto& hook = drawableHook();
                std::lock_guard lock(hook.mutex);
                cb = hook.onPresent;
            }
            if (cb)
                cb();
        });
        class_addMethod(c, @selector(present), presentImp, "v@:");
        objc_registerClassPair(c);
        return c;
    }();
    {
        auto& hook = drawableHook();
        std::lock_guard lock(hook.mutex);
        hook.onPresent = [onPresent copy];
    }
    return [cls new];
}

void testPresentationQueueDoesNotStall(id<MTLDevice> device, id<MTLTexture> target)
{
    id<MTLCommandQueue> q0 = [device newCommandQueue];
    id<MTLCommandQueue> q1 = [device newCommandQueue];

    dispatch_semaphore_t presEntered = dispatch_semaphore_create(0);
    dispatch_semaphore_t proceedPres = dispatch_semaphore_create(0);
    dispatch_semaphore_t presDone = dispatch_semaphore_create(0);
    __block BOOL accepted = NO;
    __block id<MTLCommandBuffer> cbPres = nil;

    id<MTLDrawable> drawable = makeTestDrawable(^{
        dispatch_semaphore_signal(presEntered);
        dispatch_semaphore_wait(proceedPres, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
        id<MTLCommandBuffer> cb = [q1 commandBuffer];
        encodeRenderPass(cb, target);
        cbPres = cb;
        accepted = submitToFIFO(cb);
        dispatch_semaphore_signal(presDone);
    });

    id<MTLCommandBuffer> cb0 = [q0 commandBuffer];
    [cb0 presentDrawable:drawable];
    [cb0 commit];
    require(dispatch_semaphore_wait(presEntered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "dm35 presentation callback did not start");

    auto workerGate = std::make_shared<WorkerGate>();
    id<MTLCommandBuffer> holder = pauseWorker(device, workerGate);

    dispatch_semaphore_signal(proceedPres);
    const bool unstalled =
        dispatch_semaphore_wait(presDone, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC)) == 0;
    dispatch_semaphore_signal(workerGate->release);

    boundedWait(^{
        [holder waitUntilCompleted];
        [cb0 waitUntilCompleted];
        if (cbPres)
            [cbPres waitUntilCompleted];
    }, "dm35 presentation fixture did not complete");
    {
        auto& hook = drawableHook();
        std::lock_guard lock(hook.mutex);
        hook.onPresent = nil;
    }

    require(unstalled && accepted && cbPres && cbPres.status == MTLCommandBufferStatusCompleted && !cbPres.error,
            "dm35 presentation queue stalled in commitAndWaitUntilSubmitted");
}

void testNormalCallerStillWaits(id<MTLDevice> device, id<MTLTexture> target)
{
    auto workerGate = std::make_shared<WorkerGate>();
    id<MTLCommandBuffer> holder = pauseWorker(device, workerGate);

    id<MTLCommandQueue> q = [device newCommandQueue];
    const unsigned rendersBefore = readStats().renders;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    encodeRenderPass(cb, target);

    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    std::atomic<BOOL> accepted{NO};
    std::atomic<unsigned> rendersAtReturn{0};
    std::thread caller([&] {
        @autoreleasepool {
            const BOOL ok = submitToFIFO(cb);
            rendersAtReturn.store(readStats().renders, std::memory_order_release);
            accepted.store(ok, std::memory_order_release);
            dispatch_semaphore_signal(done);
        }
    });

    const bool early = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_MSEC)) == 0;
    dispatch_semaphore_signal(workerGate->release);
    const bool finished = early || dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0;
    caller.join();
    [holder waitUntilCompleted];
    [cb waitUntilCompleted];
    require(!early && finished && accepted.load(std::memory_order_acquire) &&
            rendersAtReturn.load(std::memory_order_acquire) >= rendersBefore + 1 &&
            cb.status == MTLCommandBufferStatusCompleted && !cb.error,
            "dm35 normal caller thread did not wait in commitAndWaitUntilSubmitted");
}

} // namespace dm35Fixture

static void dm35(id<MTLDevice> device, char** argv)
{
    (void)argv;
    id<MTLTexture> target = dm35Fixture::makeRenderTarget(device);
    dm35Fixture::testCallbacksQueueDoesNotStall(device, target);
    dm35Fixture::testCustomCompletionQueueDoesNotStall(device, target);
    dm35Fixture::testPresentationQueueDoesNotStall(device, target);
    dm35Fixture::testNormalCallerStillWaits(device, target);
    puts("dm-35: callbacks, custom completion, and presentation queues did not stall in commitAndWaitUntilSubmitted");
}
