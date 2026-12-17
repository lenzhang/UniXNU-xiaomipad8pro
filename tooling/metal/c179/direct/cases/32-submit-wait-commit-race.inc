/* SPDX-License-Identifier: MIT */
// dm-32: P1-1 regression — commit must publish DirectFencePoint::externallyGated
// and NAMDirectSharedEvent committed-signal promises only after queueBuffer: has
// established the final queue-gated state (no rollback window / TOCTOU race).

namespace dm32Fixture {

void spinUs(unsigned us)
{
    if (!us)
        return;
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < until)
        std::this_thread::yield();
}

void testEventPromiseRace(id<MTLDevice> device)
{
    id<MTLCommandQueue> q1 = [device newCommandQueue];
    id<MTLCommandQueue> q2 = [device newCommandQueue];
    id<MTLBuffer> dst = [device newBufferWithLength:64 options:shared];
    id<MTLSharedEvent> satisfied = [device newSharedEvent];
    satisfied.signaledValue = 1;
    id<MTLSharedEvent> dummySig = [device newSharedEvent];

    constexpr unsigned iterations = 40;
    for (unsigned iter = 0; iter < iterations; ++iter) {
        const bool useGatedBuffer = (iter % 2) == 1;
        id<MTLSharedEvent> event = [device newSharedEvent];
        id<MTLSharedEvent> gate = [device newSharedEvent];

        id<MTLCommandBuffer> b1 = [q1 commandBuffer];
        for (unsigned k = 0; k < 200; ++k)
            [b1 encodeWaitForEvent:satisfied value:1];
        [b1 encodeSignalEvent:event value:1];
        for (unsigned k = 1; k <= 4000; ++k)
            [b1 encodeSignalEvent:dummySig value:uint64_t(iter) * 4500 + k];

        id<MTLCommandBuffer> blocker = [q1 commandBuffer];
        if (useGatedBuffer)
            [blocker encodeWaitForEvent:gate value:1];

        id<MTLCommandBuffer> b2 = [q2 commandBuffer];
        [b2 encodeWaitForEvent:event value:1];
        auto blit = [b2 blitCommandEncoder];
        [blit fillBuffer:dst range:NSMakeRange(0, 64) value:uint8_t(iter + 1)];
        [blit endEncoding];

        std::barrier sync(2);
        std::thread producer([&] {
            @autoreleasepool {
                sync.arrive_and_wait();
                [b1 commit];
            }
        });

        BOOL accepted = NO;
        std::chrono::milliseconds elapsed{0};
        sync.arrive_and_wait();
        spinUs((iter % 5) * 10);
        if (useGatedBuffer)
            [blocker commit];
        else
            [blocker enqueue];
        spinUs(20 + (iter % 5) * 30);
        const auto start = std::chrono::steady_clock::now();
        accepted = submitToFIFO(b2);
        elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        if (useGatedBuffer)
            gate.signaledValue = 1;
        else
            [blocker commit];

        producer.join();
        boundedWait(^{
            [blocker waitUntilCompleted];
            [b1 waitUntilCompleted];
            [b2 waitUntilCompleted];
        }, "dm32 event-race buffers did not complete");

        if (!accepted || elapsed.count() >= 500 ||
            blocker.status != MTLCommandBufferStatusCompleted || blocker.error ||
            b1.status != MTLCommandBufferStatusCompleted || b1.error ||
            b2.status != MTLCommandBufferStatusCompleted || b2.error ||
            event.signaledValue != 1) {
            char msg[256];
            std::snprintf(msg, sizeof(msg),
                          "dm32 event-promise race iter=%u mode=%s accepted=%d elapsed_ms=%lld "
                          "blocker=%lu b1=%lu b2=%lu ev=%llu",
                          iter, useGatedBuffer ? "gated" : "hole", int(accepted),
                          (long long)elapsed.count(), (unsigned long)blocker.status,
                          (unsigned long)b1.status, (unsigned long)b2.status,
                          (unsigned long long)event.signaledValue);
            require(false, msg);
        }
    }
}

void testFenceRollbackRace(id<MTLDevice> device)
{
    id<MTLCommandQueue> q1 = [device newCommandQueue];
    id<MTLCommandQueue> q2 = [device newCommandQueue];
    id<MTLBuffer> dst = [device newBufferWithLength:64 options:shared];
    id<MTLSharedEvent> satisfied = [device newSharedEvent];
    satisfied.signaledValue = 1;

    constexpr unsigned iterations = 40;
    for (unsigned iter = 0; iter < iterations; ++iter) {
        const bool useGatedBuffer = (iter % 2) == 1;
        id<MTLFence> fence = [device newFence];
        id<MTLSharedEvent> gate = [device newSharedEvent];

        id<MTLCommandBuffer> b1 = [q1 commandBuffer];
        for (unsigned k = 0; k < 400; ++k)
            [b1 encodeWaitForEvent:satisfied value:1];
        auto prodBlit = [b1 blitCommandEncoder];
        [prodBlit fillBuffer:dst range:NSMakeRange(0, 32) value:0x21];
        [prodBlit updateFence:fence];
        [prodBlit endEncoding];

        id<MTLCommandBuffer> blocker = [q1 commandBuffer];
        if (useGatedBuffer)
            [blocker encodeWaitForEvent:gate value:1];

        id<MTLCommandBuffer> b2 = [q2 commandBuffer];
        auto consBlit = [b2 blitCommandEncoder];
        [consBlit waitForFence:fence];
        [consBlit fillBuffer:dst range:NSMakeRange(32, 32) value:0x42];
        [consBlit endEncoding];

        std::barrier sync(2);
        std::thread producer([&] {
            @autoreleasepool {
                sync.arrive_and_wait();
                [b1 commit];
            }
        });

        sync.arrive_and_wait();
        spinUs((iter % 5) * 20);
        if (useGatedBuffer)
            [blocker commit];
        else
            [blocker enqueue];
        // Even after b1's commit has completely returned, an un-rolled-back
        // DirectFencePoint::externallyGated == false causes b2 to park for 1.8 s.
        producer.join();

        const auto start = std::chrono::steady_clock::now();
        const BOOL accepted = submitToFIFO(b2);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        if (useGatedBuffer)
            gate.signaledValue = 1;
        else
            [blocker commit];

        boundedWait(^{
            [blocker waitUntilCompleted];
            [b1 waitUntilCompleted];
            [b2 waitUntilCompleted];
        }, "dm32 fence-rollback buffers did not complete");

        if (!accepted || elapsed.count() >= 500 ||
            blocker.status != MTLCommandBufferStatusCompleted || blocker.error ||
            b1.status != MTLCommandBufferStatusCompleted || b1.error ||
            b2.status != MTLCommandBufferStatusCompleted || b2.error) {
            char msg[256];
            std::snprintf(msg, sizeof(msg),
                          "dm32 fence-rollback race iter=%u mode=%s accepted=%d elapsed_ms=%lld "
                          "blocker=%lu b1=%lu b2=%lu",
                          iter, useGatedBuffer ? "gated" : "hole", int(accepted),
                          (long long)elapsed.count(), (unsigned long)blocker.status,
                          (unsigned long)b1.status, (unsigned long)b2.status);
            require(false, msg);
        }
    }
}

void testSameQueueInterleavedHole(id<MTLDevice> device)
{
    id<MTLCommandQueue> q = [device newCommandQueue];
    id<MTLSharedEvent> satisfied = [device newSharedEvent];
    satisfied.signaledValue = 1;
    id<MTLSharedEvent> dummySig = [device newSharedEvent];

    constexpr unsigned iterations = 30;
    for (unsigned iter = 0; iter < iterations; ++iter) {
        const bool useGatedBuffer = (iter % 2) == 1;
        id<MTLSharedEvent> event = [device newSharedEvent];
        id<MTLSharedEvent> gate = [device newSharedEvent];

        // Reserve B1 ahead of the hole/gated buffer and B2 on the same queue.
        id<MTLCommandBuffer> b1 = [q commandBuffer];
        [b1 enqueue];
        for (unsigned k = 0; k < 150; ++k)
            [b1 encodeWaitForEvent:satisfied value:1];
        [b1 encodeSignalEvent:event value:1];
        for (unsigned k = 1; k <= 250; ++k)
            [b1 encodeSignalEvent:dummySig value:uint64_t(iter) * 300 + k];

        id<MTLCommandBuffer> middle = [q commandBuffer];
        if (useGatedBuffer)
            [middle encodeWaitForEvent:gate value:1];

        id<MTLCommandBuffer> b2 = [q commandBuffer];
        [b2 encodeWaitForEvent:event value:1];

        std::barrier sync(2);
        std::thread producer([&] {
            @autoreleasepool {
                sync.arrive_and_wait();
                [b1 commit];
            }
        });

        sync.arrive_and_wait();
        spinUs((iter % 4) * 15);
        if (useGatedBuffer)
            [middle commit];
        else
            [middle enqueue];
        const auto start = std::chrono::steady_clock::now();
        const BOOL accepted = submitToFIFO(b2);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        if (useGatedBuffer)
            gate.signaledValue = 1;
        else
            [middle commit];

        producer.join();
        boundedWait(^{
            [b1 waitUntilCompleted];
            [middle waitUntilCompleted];
            [b2 waitUntilCompleted];
        }, "dm32 same-queue hole buffers did not complete");

        require(accepted && elapsed.count() < 500 &&
                b1.status == MTLCommandBufferStatusCompleted && !b1.error &&
                middle.status == MTLCommandBufferStatusCompleted && !middle.error &&
                b2.status == MTLCommandBufferStatusCompleted && !b2.error &&
                event.signaledValue == 1,
                "dm32 same-queue hole between B1 and B2 parked or failed");
    }
}

} // namespace dm32Fixture

static void dm32(id<MTLDevice> device, char** argv)
{
    (void)argv;
    dm32Fixture::testEventPromiseRace(device);
    dm32Fixture::testFenceRollbackRace(device);
    dm32Fixture::testSameQueueInterleavedHole(device);
    puts("dm-32: concurrent commit event-promise and fence gating stayed race-free");
}
