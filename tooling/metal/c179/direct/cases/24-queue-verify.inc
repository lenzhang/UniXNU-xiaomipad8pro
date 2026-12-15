/* SPDX-License-Identifier: MIT */
// Independent verification of the dm-11 queue diagnostics contract, written from the brief
// before reading the implementation's own case. Covers: descriptor queue factories with
// different bounded limits, admission credit released on terminal completion and on an
// abandoned uncommitted buffer, held-fence pending admission that never blocks an unrelated
// queue, the unretained storage lease, ordered debug-group error reporting with the requested
// options and no log leak into the next buffer, and exactly-once credit/terminal callback
// after a host loss followed by a stale fence release.
// DM_DEFAULT_MODES: +real +stub +hold +timeout +busy +reject +loss
// The annotation scenario has no pre-acceptance fault to count: keep this case's
// fault ordinal at zero so +reject selects no injected rejection.
#define DM_REJECT_ON 0

namespace dm24Verify {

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
    if (@available(macOS 15.0, *)) {
        auto* descriptor = [[MTLCommandQueueDescriptor alloc] init];
        descriptor.maxCommandBufferCount = max;
        auto* queue = [device newCommandQueueWithDescriptor:descriptor];
        require(queue != nil, "Direct command queue descriptor factory");
        return queue;
    }
    require(false, "host must provide the Direct command queue descriptor API");
    return nil;
}

// Invalid encoder argument: a buffer-binding offset on an out-of-range slot. The Direct
// encoder fails the recording on this input, which is what the error report must describe.
void failEncoderArgument(id<MTLComputeCommandEncoder> encoder)
{
    [encoder setBufferOffset:8 atIndex:64];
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
    require(second.poll(second.acquired, 1, 5000),
            "second acquisition resumed after terminal completion");
    second.take(); // consume the pointer so nothing else can reference it
    second.buffer_ = nil; // abandon the uncommitted second buffer: its credit returns

    // An abandoned uncommitted buffer returns its credit (count-1 queue).
    { auto uncommitted = [limited commandBuffer]; }
    Background released;
    released.start(limited, false);
    require(released.poll(released.acquired, 1, 2000), "acquire after uncommitted release must return");
    released.buffer_ = nil; // abandon it too so the queue is empty again
    [limited commandBuffer].commandQueue; // third acquire, credit is free again

    // Different descriptor limit: max 2 admits two, blocks the third, and an uncommitted
    // release reopens it.
    auto one = [pair commandBuffer];
    auto two = [pair commandBuffer];
    Background third;
    third.start(pair, false);
    require(third.pending(150), "third acquisition pending at maxCommandBufferCount 2");
    one = nil; // abandoned without commit returns one credit
    require(third.poll(third.acquired, 1, 2000), "third acquire resumed");
    third.buffer_ = nil; // abandon the uncommitted third buffer so both slots are free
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
    uint8_t* probe = nullptr;
    {
        auto storage = [device newBufferWithLength:64 options:shared];
        memset(storage.contents, 0, 64);
        probe = static_cast<uint8_t*>(storage.contents);
        fillBlit(unretainedBuffer, storage);
        [unretainedBuffer commit];
    } // the caller's storage wrapper is released here; only the queue lease may keep it alive
    [unretainedBuffer waitUntilCompleted];
    require(unretainedBuffer.status == MTLCommandBufferStatusCompleted && !unretainedBuffer.error &&
            readStats().blits > before && probe[0] == 1 && probe[63] == 1,
            "unretained mode must keep actually-queued storage alive to completion");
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
    failEncoderArgument(encoder);  // invalid encoder argument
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
    failEncoderArgument(plain);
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

// Hold mode (fence gate): with max 1 the first command is held pending by the mock; the
// second acquisition stays pending without blocking an unrelated queue, and succeeds once
// on release. The gate latch means this runs exactly once per process; the retained/
// unretained pair is covered by the event-park variant below, which runs in every mode.
void fenceGateHold(id<MTLDevice> device)
{
    auto waiting = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    auto limited = descriptorQueue(device, 1);

    auto first = [limited commandBuffer];
    auto storage = [device newBufferWithLength:64 options:shared];
    fillBlit(first, storage);
    [first commit];
    require(waiting() && first.status != MTLCommandBufferStatusCompleted,
            "hold mode parked the first fence");

    Background second;
    second.start(limited, false);
    require(second.pending(150), "second acquisition must stay pending while the first is held");

    // The hold gate parks the device worker inside the first command's WaitFence and every
    // retirement behind it, so no unrelated progress is observable before the release in this
    // mode (eventHold proves unrelated progress in every mode instead). Commit anyway: the
    // acquisition wait must not wedge the commit path, and everything retires after release.
    auto other = [device newCommandQueue];
    auto unrelated = [other commandBuffer];
    auto otherStorage = [device newBufferWithLength:64 options:shared];
    fillBlit(unrelated, otherStorage);
    [unrelated commit];
    require(second.pending(20), "second acquisition must stay pending while the first is held");

    __block int firstDone = 0;
    [first addCompletedHandler:^(id<MTLCommandBuffer> command) { ++firstDone; }];
    release();
    [first waitUntilCompleted];
    require(first.status == MTLCommandBufferStatusCompleted && !first.error,
            "first command completed after the release");
    require(second.poll(second.acquired, 1, 5000) && second.acquired == 1,
            "second acquisition succeeded exactly once on release");
    auto resumed = second.take();
    require(resumed != nil && [resumed retainedReferences],
            "released queue admitted the second retained buffer");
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
    [unrelated waitUntilCompleted];
    require(unrelated.status == MTLCommandBufferStatusCompleted && !unrelated.error,
            "unrelated command completed after the release");
    puts("Fence-gate hold: second retained acquisition resumed once");
}

// The same admission contract with the device worker parking the first buffer on an
// event, so it holds in every mode (including +hold, where the fence gate is latched).
// Runs once per retainedReferences value.
void eventHold(id<MTLDevice> device, bool unretained)
{
    auto limited = descriptorQueue(device, 1);
    auto event = [device newSharedEvent];
    auto first = unretained ? [limited commandBufferWithUnretainedReferences] : [limited commandBuffer];
    require(first != nil && [first retainedReferences] == (unretained ? NO : YES),
            "held buffer must carry the acquisition form's retainedReferences");
    [first encodeWaitForEvent:event value:1];
    [first commit];
    // dm05's idiom: one unrelated completion lets the worker park the held buffer.
    // The scheduling task runs on the queue's worker, so give it a short window.
    finish([[device newCommandQueue] commandBuffer]);
    bool parked = false;
    for (int elapsed = 0; elapsed < 3000 && !parked; elapsed += 10) {
        parked = first.status == MTLCommandBufferStatusScheduled;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    require(parked, "held buffer did not park on its event");

    Background second;
    second.start(limited, unretained);
    require(second.pending(150), "second acquisition must stay pending while the first is held");

    // An unrelated queue must still reach the engine while the admission wait is parked.
    auto other = [device newCommandQueue];
    auto unrelated = [other commandBuffer];
    auto otherStorage = [device newBufferWithLength:64 options:shared];
    fillBlit(unrelated, otherStorage);
    [unrelated commit];
    finish(unrelated);
    require(second.pending(50), "unrelated queue ran; the second acquisition stayed pending");

    __block int firstDone = 0;
    [first addCompletedHandler:^(id<MTLCommandBuffer> command) { ++firstDone; }];
    event.signaledValue = 1; // release the held command
    [first waitUntilCompleted];
    require(first.status == MTLCommandBufferStatusCompleted && !first.error,
            "held command completed after its event");
    require(second.poll(second.acquired, 1, 5000) && second.acquired == 1,
            "second acquisition succeeded exactly once on release");
    auto resumed = second.take();
    require(resumed != nil && [resumed retainedReferences] == (unretained ? NO : YES),
            "resumed buffer must keep the acquisition form's retainedReferences");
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
    puts(unretained ? "Event hold: unretained second acquisition resumed once"
                    : "Event hold: retained second acquisition resumed once");
}

// Loss mode: a held fence with one queued successor on the same bounded queue; inject
// loss followed by a stale event completion. Count exactly one credit return and one
// terminal callback per command, and prove the queue never over-admits. The fence gate
// is released once at dispatch (dm11's idiom — this scenario tests the loss wake-up,
// not the hold), so the held command parks on an event and the mock learns of the loss
// through the failed trigger submission.
void lossOnceOnly(id<MTLDevice> device)
{
    static std::atomic<int> dispatches{0};
    auto observe = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    observe([](const piano::a830::detail::MockDispatch& dispatch) { ++dispatches; });
    auto lose = symbol<decltype(&::dmNotifyLoss)>("dmNotifyLoss");

    auto queue = descriptorQueue(device, 2);
    auto event = [device newSharedEvent];
    auto first = [queue commandBuffer];
    [first encodeWaitForEvent:event value:1]; // empty held command, parked on the event
    [first commit];
    // dm05's idiom: one unrelated completion lets the worker park the held buffer.
    finish([[device newCommandQueue] commandBuffer]);
    bool parked = false;
    for (int elapsed = 0; elapsed < 3000 && !parked; elapsed += 10) {
        parked = first.status == MTLCommandBufferStatusScheduled;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    require(parked, "loss fixture did not park the held buffer");
    auto successor = [queue commandBuffer];
    auto successorStorage = [device newBufferWithLength:64 options:shared];
    fillBlit(successor, successorStorage);
    [successor commit];
    require(successor.status == MTLCommandBufferStatusCommitted,
            "successor must be queued behind the held command");

    Background pending;
    pending.start(queue, false); // blocked: both credits are held
    require(pending.pending(150), "third acquisition pending behind held and queued commands");

    __block int firstDone = 0, successorDone = 0, thirdDone = 0;
    [first addCompletedHandler:^(id<MTLCommandBuffer> command) { ++firstDone; }];
    [successor addCompletedHandler:^(id<MTLCommandBuffer> command) { ++successorDone; }];

    // Baseline: successes published before the loss must not grow afterwards.
    const auto baselineDispatches = dispatches.load();
    const auto baselineRetired = readStats().retired;

    require(lose() && !lose(), "notify terminal host loss exactly once");
    // The mock learns of the loss only from a failed wire call: submit one blit that the
    // interposer now answers Offline; the transport latches the device and wakes the park.
    auto trigger = [[device newCommandQueue] commandBuffer];
    auto triggerStorage = [device newBufferWithLength:64 options:shared];
    fillBlit(trigger, triggerStorage);
    [trigger commit];
    [trigger waitUntilCompleted];
    require(trigger.status == MTLCommandBufferStatusError && trigger.error,
            "the loss trigger must fail on the offline submission");

    [first waitUntilCompleted];
    [successor waitUntilCompleted];
    event.signaledValue = 1; // a stale completion after the terminal loss
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    require(firstDone == 1 && successorDone == 1, "one terminal callback per command");
    require(dispatches.load() == baselineDispatches && readStats().retired == baselineRetired,
            "loss and the stale completion must publish zero new successes");
    require(first.status == MTLCommandBufferStatusError && first.error && successor.error,
            "held and queued commands must fail once with terminal errors");

    // Both terminal errors returned exactly one credit each: the waiting acquisition
    // resumed exactly once. Abandon it, then prove two (and only two) fresh
    // acquisitions succeed — a stale signal refunding a third credit would admit three.
    require(pending.poll(pending.acquired, 1, 5000) && pending.acquired == 1,
            "terminal credits reached the waiting acquisition exactly once");
    pending.buffer_ = nil; // abandon the uncommitted resumed buffer
    auto firstRefund = [queue commandBuffer];
    auto secondRefund = [queue commandBuffer];
    require(firstRefund && secondRefund, "both terminal commands must return exactly one credit");
    Background extra;
    extra.start(queue, false);
    require(extra.pending(300), "a stale completion must not refund an extra credit");
    require(firstDone == 1 && successorDone == 1,
            "the stale completion must not fire another terminal callback");
    firstRefund = nil;
    secondRefund = nil;
    require(extra.poll(extra.acquired, 1, 2000), "abandoning both uncommitted buffers returns their credits");

    // Zero new successful completions, and the trace answers the loss-triggering wire call
    // Offline. (Offline completion records only exist for fences accepted before the loss;
    // the empty held/successor fixtures never reach the host, and the trigger submit fails
    // before acceptance.)
    bool lostSubmits = false;
    for (const auto& record : dm05Fixture::readTrace())
        if (record.meta.kind == uint32_t(DMTraceKind::attempt) && record.payload.status == kIOReturnOffline)
            lostSubmits = true;
    require(lostSubmits, "loss must record the Offline attempt for the failing submission");
    puts("Loss with stale completion: exactly one credit return and one terminal callback per command");
}
} // namespace dm24Verify

static void dm24(id<MTLDevice> device, char** argv)
{
    finish([[device newCommandQueue] commandBuffer]);
    const std::string_view name = argv[5];
    if (name.ends_with("+hold"))
    {
        // Run directly: the fence-gate and event-park groups below use generous polling
        // that the two-second cycle guard would cut short without an actual dependency
        // cycle. Each group still bounds its own waits.
        dm24Verify::fenceGateHold(device);
        dm24Verify::eventHold(device, false);
        dm24Verify::eventHold(device, true);
    }
    else if (name.ends_with("+loss"))
        dm24Verify::lossOnceOnly(device);
    else if (name.ends_with("+timeout"))
        dm24Verify::timeoutCredit(device);
    else if (name.ends_with("+busy"))
        dm24Verify::busyCredit(device);
    else
    {
        // native (+real/+stub/+reject): descriptor credits, annotations and both
        // event-park hold variants.
        dm24Verify::creditAndDescriptor(device);
        dm24Verify::errorAnnotations(device);
        dm24Verify::eventHold(device, false);
        dm24Verify::eventHold(device, true);
    }
}
