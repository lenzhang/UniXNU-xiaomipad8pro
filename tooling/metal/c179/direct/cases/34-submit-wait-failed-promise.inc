/* SPDX-License-Identifier: MIT */
// dm-34: P1-3 regression — finishExecutionAt: must clear committed-signal
// promises before setting _status, releasing residency/deallocators, or
// dispatching completion handlers, so a failing producer never leaves a stale
// promise visible to its completion handler or resource waiters.

namespace dm34Fixture {

id<MTLTexture> makeRenderTarget(id<MTLDevice> device)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:16 height:16 mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> tex = [device newTextureWithDescriptor:desc];
    require(tex != nil, "dm34 create render target");
    return tex;
}

void encodeFailingRenderPass(id<MTLCommandBuffer> cb, id<MTLTexture> target)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto enc = [cb renderCommandEncoderWithDescriptor:pass];
    // Missing render pipeline fails on worker during runTasksFrom:, before later tasks run.
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
}

void testCompletionHandlerCommitsWaiter(id<MTLDevice> device, id<MTLTexture> target)
{
    id<MTLCommandQueue> q1 = [device newCommandQueue];
    id<MTLCommandQueue> q2 = [device newCommandQueue];
    id<MTLCommandQueue> q3 = [device newCommandQueue];
    id<MTLSharedEvent> dummy = [device newSharedEvent];

    constexpr unsigned iterations = 20;
    for (unsigned iter = 0; iter < iterations; ++iter) {
        id<MTLSharedEvent> event = [device newSharedEvent];
        id<MTLSharedEvent> chain = [device newSharedEvent];
        id<MTLCommandBuffer> b1 = [q1 commandBuffer];
        encodeFailingRenderPass(b1, target);
        // Pad _promisedEvents before event so a post-handler clearCommittedSignal
        // loop leaves event's stale promise live while the handler runs.
        for (unsigned k = 1; k <= 3000; ++k)
            [b1 encodeSignalEvent:dummy value:uint64_t(iter) * 3500 + k];
        [b1 encodeSignalEvent:event value:1];

        id<MTLCommandBuffer> b2 = [q2 commandBuffer];
        [b2 encodeWaitForEvent:event value:1];
        [b2 encodeSignalEvent:chain value:1];

        dispatch_semaphore_t handlerCommitted = dispatch_semaphore_create(0);
        __block BOOL sawError = NO;
        [b1 addCompletedHandler:^(id<MTLCommandBuffer> completed) {
            sawError = completed.status == MTLCommandBufferStatusError;
            [b2 commit];
            dispatch_semaphore_signal(handlerCommitted);
        }];

        [b1 commit];
        require(dispatch_semaphore_wait(handlerCommitted, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
                "dm34 failing producer completion handler did not run");

        id<MTLCommandBuffer> b3 = [q3 commandBuffer];
        [b3 encodeWaitForEvent:chain value:1];
        const auto start = std::chrono::steady_clock::now();
        const BOOL accepted = submitToFIFO(b3);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        // Only the caller releases event after commitAndWaitUntilSubmitted returns.
        event.signaledValue = 1;

        boundedWait(^{
            [b1 waitUntilCompleted];
            [b2 waitUntilCompleted];
            [b3 waitUntilCompleted];
        }, "dm34 completion-handler waiter chain did not complete");

        if (!sawError || !accepted || elapsed.count() >= 500 ||
            b1.status != MTLCommandBufferStatusError ||
            b2.status != MTLCommandBufferStatusCompleted || b2.error ||
            b3.status != MTLCommandBufferStatusCompleted || b3.error ||
            chain.signaledValue != 1) {
            char msg[256];
            std::snprintf(msg, sizeof(msg),
                          "dm34 completion handler saw stale promise iter=%u sawError=%d accepted=%d "
                          "elapsed_ms=%lld b1=%lu b2=%lu b3=%lu chain=%llu",
                          iter, int(sawError), int(accepted), (long long)elapsed.count(),
                          (unsigned long)b1.status, (unsigned long)b2.status, (unsigned long)b3.status,
                          (unsigned long long)chain.signaledValue);
            require(false, msg);
        }
    }
}

void testDeallocatorSeesClearedPromise(id<MTLDevice> device, id<MTLTexture> target)
{
    id<MTLCommandQueue> q1 = [device newCommandQueue];
    id<MTLCommandQueue> q2 = [device newCommandQueue];
    id<MTLSharedEvent> event = [device newSharedEvent];

    dispatch_semaphore_t deallocEntered = dispatch_semaphore_create(0);
    dispatch_semaphore_t callerDone = dispatch_semaphore_create(0);

    const size_t page = getpagesize();
    void* pages = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    require(pages != MAP_FAILED, "dm34 mmap deallocator fixture");

    id<MTLCommandBuffer> b1 = [q1 commandBuffer];
    @autoreleasepool {
        auto buf = [device newBufferWithBytesNoCopy:pages length:page options:shared
            deallocator:^(void* addr, NSUInteger len) {
                dispatch_semaphore_signal(deallocEntered);
                dispatch_semaphore_wait(callerDone, dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC));
                munmap(addr, len);
            }];
        require(buf != nil, "dm34 noCopy buffer");
        auto blit = [b1 blitCommandEncoder];
        [blit fillBuffer:buf range:NSMakeRange(0, 64) value:0x33];
        [blit endEncoding];
    }
    encodeFailingRenderPass(b1, target);
    [b1 encodeSignalEvent:event value:1];
    [b1 commit];

    require(dispatch_semaphore_wait(deallocEntered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "dm34 failing producer deallocator did not run");

    id<MTLCommandBuffer> b2 = [q2 commandBuffer];
    [b2 encodeWaitForEvent:event value:1];
    const auto start = std::chrono::steady_clock::now();
    const BOOL accepted = submitToFIFO(b2);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    dispatch_semaphore_signal(callerDone);
    event.signaledValue = 1;

    boundedWait(^{
        [b1 waitUntilCompleted];
        [b2 waitUntilCompleted];
    }, "dm34 deallocator waiter did not complete");

    if (!accepted || elapsed.count() >= 500 ||
        b1.status != MTLCommandBufferStatusError ||
        b2.status != MTLCommandBufferStatusCompleted || b2.error) {
        char msg[256];
        std::snprintf(msg, sizeof(msg),
                      "dm34 residency teardown saw stale promise accepted=%d elapsed_ms=%lld b1=%lu b2=%lu",
                      int(accepted), (long long)elapsed.count(),
                      (unsigned long)b1.status, (unsigned long)b2.status);
        require(false, msg);
    }
}

void testSucceedingProducerStillSatisfiesWaiter(id<MTLDevice> device, id<MTLTexture> target)
{
    id<MTLCommandQueue> q1 = [device newCommandQueue];
    id<MTLCommandQueue> q2 = [device newCommandQueue];
    id<MTLSharedEvent> event = [device newSharedEvent];

    id<MTLCommandBuffer> prod = [q1 commandBuffer];
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    [[prod renderCommandEncoderWithDescriptor:pass] endEncoding];
    [prod encodeSignalEvent:event value:1];
    [prod commit];

    const unsigned rendersBefore = readStats().renders;
    id<MTLCommandBuffer> cons = [q2 commandBuffer];
    [cons encodeWaitForEvent:event value:1];
    [[cons renderCommandEncoderWithDescriptor:pass] endEncoding];
    require(submitToFIFO(cons), "dm34 succeeding producer waiter rejected");
    [cons waitUntilCompleted];   // the call returns at submission (dm-117)
    require(readStats().renders >= rendersBefore + 1 &&
            cons.status == MTLCommandBufferStatusCompleted && !cons.error &&
            event.signaledValue == 1,
            "dm34 succeeding producer waiter did not wait for completion");
    [prod waitUntilCompleted];
    require(prod.status == MTLCommandBufferStatusCompleted && !prod.error,
            "dm34 succeeding producer failed");
}

} // namespace dm34Fixture

static void dm34(id<MTLDevice> device, char** argv)
{
    (void)argv;
    id<MTLTexture> target = dm34Fixture::makeRenderTarget(device);
    dm34Fixture::testCompletionHandlerCommitsWaiter(device, target);
    dm34Fixture::testDeallocatorSeesClearedPromise(device, target);
    dm34Fixture::testSucceedingProducerStillSatisfiesWaiter(device, target);
    puts("dm-34: failing producer cleared committed-signal promises before status, residency teardown, and handlers");
}
