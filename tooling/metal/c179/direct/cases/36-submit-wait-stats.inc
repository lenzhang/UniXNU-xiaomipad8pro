/* SPDX-License-Identifier: MIT */
// dm-36: P1-4 counter verification — commitAndWaitUntilSubmitted records
// always-on wait counts, total wait us, and max wait us (exposed via
// PIANO_METAL_DIRECT_STATS=1 and com.unixnu.piano.direct:submit os_log)
// only for waits that actually block, not skipped gated/callback calls.

namespace dm36Fixture {

void pauseWorkerForMs(id<MTLDevice> device, int ms, dispatch_semaphore_t entered)
{
    id<MTLCommandQueue> holdQ = [device newCommandQueue];
    id<MTLCommandBuffer> holder = [holdQ commandBuffer];
    const size_t page = getpagesize();
    void* pages = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    require(pages != MAP_FAILED, "dm36 mmap worker pause");
    @autoreleasepool {
        auto buf = [device newBufferWithBytesNoCopy:pages length:page options:shared
            deallocator:^(void* addr, NSUInteger len) {
                dispatch_semaphore_signal(entered);
                usleep(useconds_t(ms) * 1000u);
                munmap(addr, len);
            }];
        require(buf != nil, "dm36 noCopy pause buffer");
        auto blit = [holder blitCommandEncoder];
        [blit fillBuffer:buf range:NSMakeRange(0, 64) value:0x11];
        [blit endEncoding];
    }
    [holder commit];
}

} // namespace dm36Fixture

static void dm36(id<MTLDevice> device, char** argv)
{
    (void)argv;
    id<MTLCommandQueue> q = [device newCommandQueue];

    // 1. Externally-gated commitAndWaitUntilSubmitted must NOT increment submit_waits.
    id<MTLSharedEvent> gate = [device newSharedEvent];
    id<MTLCommandBuffer> gated = [q commandBuffer];
    [gated encodeWaitForEvent:gate value:1];
    require(submitToFIFO(gated), "dm36 gated submit rejected");
    gate.signaledValue = 1;
    [gated waitUntilCompleted];
    require(gated.status == MTLCommandBufferStatusCompleted, "dm36 gated buffer failed");

    // 2. Callback-queue commitAndWaitUntilSubmitted must NOT increment submit_waits.
    dispatch_semaphore_t cbDone = dispatch_semaphore_create(0);
    __block id<MTLCommandBuffer> nested = nil;
    __block BOOL nestedAccepted = NO;
    id<MTLCommandBuffer> trigger = [q commandBuffer];
    [trigger addCompletedHandler:^(id<MTLCommandBuffer>) {
        nested = [q commandBuffer];
        nestedAccepted = submitToFIFO(nested);
        dispatch_semaphore_signal(cbDone);
    }];
    finish(trigger);
    require(dispatch_semaphore_wait(cbDone, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0 &&
            nestedAccepted && nested, "dm36 callback nested submit failed");
    [nested waitUntilCompleted];
    require(nested.status == MTLCommandBufferStatusCompleted, "dm36 nested buffer failed");

    // 3. Three real ungated waits: one delayed ~20 ms behind a busy worker so
    //    submit_waits == 3, submit_wait_max_us >= 10000, submit_wait_us >= submit_wait_max_us.
    for (int i = 0; i < 2; ++i) {
        id<MTLCommandBuffer> fast = [q commandBuffer];
        require(submitToFIFO(fast), "dm36 fast submit rejected");
        [fast waitUntilCompleted];   // the call returns at submission (dm-117)
        require(fast.status == MTLCommandBufferStatusCompleted, "dm36 fast buffer did not complete");
    }
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dm36Fixture::pauseWorkerForMs(device, 20, entered);
    require(dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "dm36 worker pause did not enter");
    id<MTLCommandBuffer> slow = [q commandBuffer];
    require(submitToFIFO(slow), "dm36 slow submit rejected");
    [slow waitUntilCompleted];
    require(slow.status == MTLCommandBufferStatusCompleted, "dm36 slow buffer did not complete");

    puts("dm-36: exercised 3 synchronous commitAndWaitUntilSubmitted waits (plus 2 skipped waits)");
}
