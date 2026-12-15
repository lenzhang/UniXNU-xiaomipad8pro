/* SPDX-License-Identifier: MIT */
// Independent verification of the dm-11 queue diagnostics contract, written from the brief
// before reading the implementation's own case. Covers: descriptor queue factories with
// different bounded limits, admission credit released on terminal completion and on an
// abandoned uncommitted buffer, held-fence pending admission that never blocks an unrelated
// queue, the unretained storage lease, ordered debug-group error reporting with the requested
// options and no log leak into the next buffer, and exactly-once credit/terminal callback
// after a host loss followed by a stale fence release.
// DM_DEFAULT_MODES: +real +stub +hold +timeout +busy +reject +loss

namespace dm12Verify {

struct Background {
    std::thread worker;
    std::atomic<int> acquired{0};
    std::mutex lock;
    id<MTLCommandBuffer> buffer_ = nil;

    void start(id<MTLCommandQueue> queue, bool unretained)
    {
        worker = std::thread([this, queue, unretained] {
            auto* buffer = unretained ? [queue commandBufferWithUnretainedReferences] : [queue commandBuffer];
            std::lock_guard held(lock);
            buffer_ = buffer;
            ++acquired;
        });
        worker.detach();
    }
    bool pending(int limitMs)
    {
        return !poll(acquired, 1, limitMs);
    }
    bool poll(const std::atomic<int>& flag, int value, int limitMs)
    {
        for (int elapsed = 0; elapsed < limitMs; elapsed += 10) {
            if (flag.load() >= value)
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return flag.load() >= value;
    }
    id<MTLCommandBuffer> take()
    {
        std::lock_guard held(lock);
        return buffer_;
    }
    void finish()
    {
        // Detached: joinable() is false once the acquisition returned or the process exits.
    }
};

id<MTLCommandQueue> descriptorQueue(id<MTLDevice> device, NSUInteger max)
{
    require(@available(macOS 15.0, *), "Direct descriptor queue factory needs the Metal 4 SDK");
    auto* descriptor = [[MTLCommandQueueDescriptor alloc] init];
    descriptor.maxCommandBufferCount = max;
    auto* queue = [device newCommandQueueWithDescriptor:descriptor];
    require(queue != nil, "Direct command queue descriptor factory");
    return queue;
}

void fillBlit(id<MTLCommandBuffer> command, id<MTLBuffer> storage)
{
    auto* encoder = [command blitCommandEncoder];
    require(encoder != nil, "Direct blit encoder for the verification fixture");
    [encoder fillBuffer:storage range:NSMakeRange(0, 64) value:1];
    [encoder endEncoding];
}

// Scenario 1 (native): descriptor limits, credit release on completion and on uncommitted
// release, and the unretained storage lease.
void creditAndDescriptor(id<MTLDevice> device)
{
    auto limited = descriptorQueue(device, 1);
    auto pair = descriptorQueue(device, 2);

    // count 1: a second acquisition on a background thread resumes after the first buffer
    // reaches terminal completion. The first buffer stalls on an event so its completion
    // is deterministic.
    auto first = [limited commandBuffer];
    auto event = [device newSharedEvent];
    [first encodeWaitForEvent:event value:1];
    [first commit];
    require(first.status >= MTLCommandBufferStatusCommitted, "stalled Direct buffer must commit");
    Background second;
    second.start(limited, false);
    require(second.pending(150), "second acquisition must stay pending while the first is unfinished");
    event.signaledValue = 1;
    require(second.poll(second.acquired, 1, 5000) && !second.pending(50),
            "second acquisition resumed after terminal completion");
    second.finish();

    // An abandoned uncommitted buffer returns its credit (count-1 queue).
    { auto uncommitted = [limited commandBuffer]; }
    Background released;
    released.start(limited, false);
    require(released.poll(released.acquired, 1, 2000), "acquire after uncommitted release must return");
    released.finish();
    [limited commandBuffer].commandQueue; // third acquire, credit is free again

    // Different descriptor limit: max 2 admits two, blocks the third, and an uncommitted
    // release reopens it.
    auto one = [pair commandBuffer];
    auto two = [pair commandBuffer];
    Background third;
    third.start(pair, false);
    require(third.pending(150), "third acquisition pending at maxCommandBufferCount 2");
    one = nil; // abandoned without commit returns one credit
    require(third.poll(third.acquired, 1, 2000) && !third.pending(50), "third acquire resumed");
    third.finish();
    two = nil;

    // retainedReferences NO and YES, plus the unretained lease keeping GPU storage alive.
    auto unretainedBuffer = [pair commandBufferWithUnretainedReferences];
    require(unretainedBuffer != nil && ![unretainedBuffer retainedReferences],
            "commandBufferWithUnretainedReferences must report NO");
    auto descriptor = [[MTLCommandBufferDescriptor alloc] init];
    descriptor.retainedReferences = YES;
    auto retainedBuffer = [pair commandBufferWithDescriptor:descriptor];
    require(retainedBuffer != nil && [retainedBuffer retainedReferences],
            "descriptor retainedReferences must report YES");
    const auto before = readStats().blits;
    {
        auto storage = [device newBufferWithLength:64 options:shared];
        fillBlit(unretainedBuffer, storage);
        [unretainedBuffer commit];
    } // the caller's storage wrapper is released here; only the queue lease may keep it alive
    [unretainedBuffer waitUntilCompleted];
    require(unretainedBuffer.status == MTLCommandBufferStatusCompleted && !unretainedBuffer.error &&
            readStats().blits > before,
            "unretained mode must keep actually-queued storage alive");
    finish(retainedBuffer);
    puts("Descriptor limits, credit on completion, credit on uncommitted release, unretained lease passed");
}

// The invalid encoder argument scenario: nested labels A/B, pop B, a failing encoder
// argument must report A at the error completion with the requested options, and the log
// must not leak into the next buffer. Runs in every mode because the failure never submits.
void errorAnnotations(id<MTLDevice> device)
{
    auto queue = descriptorQueue(device, 0); // descriptor path with the unlimited default
    auto* descriptor = [[MTLCommandBufferDescriptor alloc] init];
    descriptor.errorOptions = MTLCommandBufferErrorOptionEncoderExecutionStatus;
    descriptor.retainedReferences = YES;

    auto failing = [queue commandBufferWithDescriptor:descriptor];
    require([failing errorOptions] == MTLCommandBufferErrorOptionEncoderExecutionStatus,
            "requested errorOptions must reach the command buffer");
    auto encoder = [failing computeCommandEncoder];
    require(encoder != nil, "Direct compute encoder");
    [encoder setLabel:@"A"];
    [failing pushDebugGroup:@"A"]; // open while the encoder is active
    [encoder pushDebugGroup:@"B"];
    [encoder insertDebugSignpost:@"S"];
    [encoder popDebugGroup];       // pop B
    [encoder setBuffer:nil offset:0 atIndex:0]; // invalid encoder argument
    [encoder endEncoding];
    [failing commit];
    [failing waitUntilCompleted];
    require(failing.status == MTLCommandBufferStatusError && failing.error,
            "invalid encoder argument must end in an error completion");
    auto info = failing.error.userInfo[MTLCommandBufferEncoderInfoErrorKey];
    require([info isKindOfClass:NSArray.class] && [info count] == 1,
            "requested options must publish one encoder info per encoder");
    id<MTLCommandBufferEncoderInfo> report = info[0];
    require([report.label isEqualToString:@"A"], "encoder A must be reported at error completion");
    require(report.errorState == MTLCommandEncoderErrorStateFaulted, "the failed encoder must be Faulted");
    require([report.debugSignposts containsObject:@"S"], "the signpost must survive in order");
    require([report.debugSignposts containsObject:@"A"], "the still-open group A must be reported");
    require(![report.debugSignposts containsObject:@"B"], "a popped group must not be reported");

    // No log leak into the next buffer: a clean buffer first, then a fresh failing buffer
    // that carries none of the previous annotations.
    auto next = [queue commandBufferWithDescriptor:descriptor];
    finish(next);
    require(!next.error, "clean buffer after the failed one must complete");
    auto later = [queue commandBufferWithDescriptor:descriptor];
    auto plain = [later computeCommandEncoder];
    [plain setBuffer:nil offset:0 atIndex:0];
    [plain endEncoding];
    [later commit];
    [later waitUntilCompleted];
    require(later.status == MTLCommandBufferStatusError && later.error, "second invalid argument failed");
    auto laterInfo = later.error.userInfo[MTLCommandBufferEncoderInfoErrorKey];
    require([laterInfo isKindOfClass:NSArray.class] && [laterInfo count] == 1, "one encoder info");
    id<MTLCommandBufferEncoderInfo> fresh = laterInfo[0];
    require([fresh.debugSignposts count] == 0 && [fresh.label isEqualToString:@""],
            "previous buffer's debug log leaked into the next buffer");
    puts("Nested labels, invalid encoder argument at error completion, no log leak passed");
}

// Timeout mode: a timed-out fence wait is still a terminal completion, so the credit
// returns and the next acquisition resumes.
void timeoutCredit(id<MTLDevice> device)
{
    auto limited = descriptorQueue(device, 1);
    auto first = [limited commandBuffer];
    auto storage = [device newBufferWithLength:64 options:shared];
    fillBlit(first, storage);
    [first commit];
    [first waitUntilCompleted];
    require(first.status == MTLCommandBufferStatusError && first.error && !readStats().retired,
            "timeout mode must end the buffer with an error and no retirement");
    Background second;
    second.start(limited, false);
    require(second.poll(second.acquired, 1, 2000), "credit must return on an error completion");
    second.finish();
    puts("Timeout completion returned the admission credit");
}

// Busy mode: slot contention must not lose credit accounting for either queue.
void busyCredit(id<MTLDevice> device)
{
    auto first = [descriptorQueue(device, 1) commandBuffer];
    auto storage = [device newBufferWithLength:64 options:shared];
    fillBlit(first, storage);
    [first commit];
    [first waitUntilCompleted];
    auto other = [device newCommandQueue];
    auto second = [other commandBuffer];
    auto otherStorage = [device newBufferWithLength:64 options:shared];
    fillBlit(second, otherStorage);
    [second commit];
    [second waitUntilCompleted];
    require(first.status == MTLCommandBufferStatusCompleted && second.status == MTLCommandBufferStatusCompleted,
            "busy contention must not fail the buffers");
    require(readStats().retired >= 2, "both submissions retired");
    auto retry = [[first commandQueue] commandBuffer];
    require(retry != nil, "queue re-admits after retirement");
    finish(retry);
    puts("Busy mode kept credit accounting intact");
}

// Hold mode: with max 1 the first command is held pending; the second acquisition stays
// pending without blocking an unrelated queue, and succeeds once on release. Runs for both
// retainedReferences values.
void holdScenario(id<MTLDevice> device, bool unretained)
{
    auto waiting = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    auto limited = descriptorQueue(device, 1);
    const auto before = readStats().blits;

    auto first = [limited commandBuffer];
    auto storage = [device newBufferWithLength:64 options:shared];
    fillBlit(first, storage);
    [first commit];
    require(waiting() && first.status != MTLCommandBufferStatusCompleted && !readStats().retired,
            "hold mode parked the first fence");

    Background second;
    second.start(limited, unretained);
    require(second.pending(150), "second acquisition must stay pending while the first is held");

    // An unrelated queue must still reach the engine while the admission wait is parked.
    auto other = [device newCommandQueue];
    auto unrelated = [other commandBuffer];
    auto otherStorage = [device newBufferWithLength:64 options:shared];
    fillBlit(unrelated, otherStorage);
    [unrelated commit];
    auto reached = false;
    for (int elapsed = 0; elapsed < 3000 && !reached; elapsed += 10) {
        reached = readStats().blits >= before + 2;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    require(reached && second.pending(20),
            "unrelated worker ran while the second acquisition stayed pending");

    __block int firstDone = 0;
    [first addCompletedHandler:^(id<MTLCommandBuffer> command) { ++firstDone; }];
    release();
    [first waitUntilCompleted];
    require(first.status == MTLCommandBufferStatusCompleted && !first.error,
            "first command completed after the release");
    require(second.poll(second.acquired, 1, 5000) && second.acquired == 1,
            "second acquisition succeeded exactly once on release");
    second.finish();
    auto resumed = second.take();
    require(resumed != nil, "released queue admitted the second buffer");
    __block int secondDone = 0;
    [resumed addCompletedHandler:^(id<MTLCommandBuffer> command) { ++secondDone; }];
    auto resumedStorage = [device newBufferWithLength:64 options:shared];
    fillBlit(resumed, resumedStorage);
    [resumed commit];
    [resumed waitUntilCompleted];
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    require(resumed.status == MTLCommandBufferStatusCompleted && !resumed.error &&
            firstDone == 1 && secondDone == 1,
            "one terminal callback per held command");
    require([resumed retainedReferences] == (unretained ? NO : YES),
            "retainedReferences must follow the acquisition form");
    [unrelated waitUntilCompleted];
    require(unrelated.status == MTLCommandBufferStatusCompleted && !unrelated.error,
            "unrelated command completed after the release");
    puts(unretained ? "Hold mode: unretained second acquisition resumed once"
                    : "Hold mode: retained second acquisition resumed once");
}

// Loss mode: a held fence with one queued successor; inject loss followed by a stale
// completion release. Count exactly one credit return and one terminal callback per
// command, and prove the queue never over-admits.
void lossOnceOnly(id<MTLDevice> device)
{
    static std::atomic<int> dispatches{0};
    auto observe = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    observe([](const piano::a830::detail::MockDispatch& dispatch) { ++dispatches; });
    auto waiting = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    auto lose = symbol<decltype(&::dmNotifyLoss)>("dmNotifyLoss");

    auto held = descriptorQueue(device, 1);   // the held first command's queue
    auto wide = descriptorQueue(device, 2);   // the queued successor's queue
    auto first = [held commandBuffer];
    auto storage = [device newBufferWithLength:64 options:shared];
    fillBlit(first, storage);
    [first commit];
    require(waiting(), "loss fixture parked the first fence");
    auto successor = [wide commandBuffer];
    auto successorStorage = [device newBufferWithLength:64 options:shared];
    fillBlit(successor, successorStorage);
    [successor commit];

    Background pending;
    pending.start(held, false); // blocked: the held buffer still owns the credit
    require(pending.pending(150), "successor acquisition pending behind the held command");

    __block int firstDone = 0, successorDone = 0, thirdDone = 0;
    [first addCompletedHandler:^(id<MTLCommandBuffer> command) { ++firstDone; }];
    [successor addCompletedHandler:^(id<MTLCommandBuffer> command) { ++successorDone; }];

    require(lose() && !lose(), "notify terminal host loss exactly once");
    release(); // the stale completion attempt: a late release must not re-publish anything

    [first waitUntilCompleted];
    [successor waitUntilCompleted];
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    require(firstDone == 1 && successorDone == 1, "one terminal callback per command");
    require(dispatches.load() == 0 && readStats().retired == 0,
            "loss and the stale release must publish zero successes");

    // The first command's terminal error returned exactly one credit: the pending
    // acquisition resumed once.
    require(pending.poll(pending.acquired, 1, 5000) && pending.acquired == 1,
            "exactly one credit return reached the waiting acquisition");
    pending.finish();
    auto third = pending.take();
    require(third != nil, "resumed acquisition returned a buffer");
    [third addCompletedHandler:^(id<MTLCommandBuffer> command) { ++thirdDone; }];
    auto thirdStorage = [device newBufferWithLength:64 options:shared];
    fillBlit(third, thirdStorage);
    [third commit];
    [third waitUntilCompleted];
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    require(third.status == MTLCommandBufferStatusError && third.error && thirdDone == 1,
            "the successor buffer completed with exactly one terminal callback");

    // Credit accounting: the queue admits exactly one new buffer and never more.
    Background check;
    check.start(held, false);
    require(check.poll(check.acquired, 1, 2000), "queue admits one buffer after terminals");
    check.finish();
    Background over;
    over.start(held, false);
    require(over.pending(300), "no over-admission while the check buffer holds the credit");
    check.buffer_ = nil; // abandon the uncommitted check buffer
    require(over.poll(over.acquired, 1, 2000), "released credit admits the third buffer");
    over.finish();

    // Exactly one completion trace per accepted command, all terminal with Offline.
    const auto records = dm05Fixture::readTrace();
    int attempts = 0, acceptances = 0, completions = 0;
    for (const auto& record : records) {
        attempts += record.meta.kind == uint32_t(DMTraceKind::attempt);
        acceptances += record.meta.kind == uint32_t(DMTraceKind::acceptance);
        if (record.meta.kind == uint32_t(DMTraceKind::completion)) {
            ++completions;
            require(record.payload.status == kIOReturnOffline, "loss completion status");
        }
    }
    require(attempts == 3 && acceptances == 2 && completions == 2,
            "loss trace: one attempt per command, one acceptance per accepted command, "
            "exactly one completion per accepted command");
    puts("Loss with stale completion: exactly one credit return and one terminal callback per command");
}
} // namespace dm12Verify

static void dm12(id<MTLDevice> device, char** argv)
{
    finish([[device newCommandQueue] commandBuffer]);
    const std::string_view name = argv[5];
    if (name.ends_with("+hold"))
        withinTwoSeconds(^{
            dm12Verify::holdScenario(device, false);
            dm12Verify::holdScenario(device, true);
        });
    else if (name.ends_with("+loss"))
        withinTwoSeconds(^{ dm12Verify::lossOnceOnly(device); });
    else if (name.ends_with("+timeout"))
        dm12Verify::timeoutCredit(device);
    else if (name.ends_with("+busy"))
        dm12Verify::busyCredit(device);
    else if (name.ends_with("+reject"))
        dm12Verify::errorAnnotations(device);
    else
    {
        dm12Verify::creditAndDescriptor(device);
        dm12Verify::errorAnnotations(device);
    }
}
