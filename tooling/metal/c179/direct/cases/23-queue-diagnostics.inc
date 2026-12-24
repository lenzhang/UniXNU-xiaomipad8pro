/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +loss

namespace dm23Fixture {

id<MTLTexture> renderTexture(id<MTLDevice> device)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:8 height:8 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget;
    auto* texture = [device newTextureWithDescriptor:desc];
    require(texture != nil, "create the Direct render texture fixture");
    return texture;
}

MTLRenderPassDescriptor* renderPass(id<MTLTexture> texture)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    return pass;
}

void awaitCompletions(const std::shared_ptr<std::atomic<unsigned>>& held,
                      const std::shared_ptr<std::atomic<unsigned>>& successor)
{
    for (unsigned spin = 0; (held->load() != 1 || successor->load() != 1) && spin < 2000; ++spin)
        usleep(1000);
}

// Group 1: two descriptor-limited queues keep independent admission credits; a count-1 queue
// admits its second buffer only after the held one completes; an abandoned uncommitted buffer
// returns its credit. Nested labels report the still-open group at the error completion and the
// next buffer starts with an empty log. Retention modes round-trip, and unretained mode keeps
// GPU storage alive to completion.
void descriptorCreditsAndLabels(id<MTLDevice> device)
{
    if (@available(macOS 15.0, *)) {
        auto* small = [MTLCommandQueueDescriptor new];
        small.maxCommandBufferCount = 1;
        auto* large = [MTLCommandQueueDescriptor new];
        large.maxCommandBufferCount = 4;
        id<MTLCommandQueue> one = [device newCommandQueueWithDescriptor:small];
        id<MTLCommandQueue> four = [device newCommandQueueWithDescriptor:large];
        require(one && four, "create descriptor-limited Direct queues");

        auto* event = [device newSharedEvent];
        auto* held = [one commandBuffer];
        [held encodeWaitForEvent:event value:1];
        [held commit];
        // dm05's idiom: one unrelated completion lets the worker park the held buffer.
        finish([[device newCommandQueue] commandBuffer]);
        require(held.status == MTLCommandBufferStatusScheduled,
                "held buffer did not park before the second acquisition");

        __block id<MTLCommandBuffer> second = nil;
        auto* acquired = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            second = [one commandBuffer];
            dispatch_semaphore_signal(acquired);
        });
        require(dispatch_semaphore_wait(acquired, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC)) != 0,
                "count-1 queue admitted a second buffer while the first credit was held");

        // The larger queue's credits are independent of the parked one-credit queue.
        id<MTLCommandBuffer> firstOfFour = [four commandBuffer];
        id<MTLCommandBuffer> lastOfFour = [four commandBuffer];
        require(firstOfFour && lastOfFour, "four-credit queue did not admit two buffers without blocking");

        event.signaledValue = 1;
        [held waitUntilCompleted];
        require(held.status == MTLCommandBufferStatusCompleted && !held.error,
                "held buffer did not complete after its event");
        require(dispatch_semaphore_wait(acquired, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0 && second,
                "count-1 second acquisition did not resume after completion");

        // Abandoning the uncommitted buffer returns its credit without any terminal completion.
        second = nil;
        __block id<MTLCommandBuffer> reused = nil;
        auto* abandoned = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            reused = [one commandBuffer];
            dispatch_semaphore_signal(abandoned);
        });
        require(dispatch_semaphore_wait(abandoned, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0 && reused,
                "abandoning the uncommitted buffer did not return its credit");
        [reused commit];
        finish(reused);
    } else {
        require(false, "host must provide the command queue descriptor API");
    }

    auto* queue = [device newCommandQueue];
    auto* texture = renderTexture(device);
    auto* policy = [MTLCommandBufferDescriptor new];
    policy.errorOptions = MTLCommandBufferErrorOptionEncoderExecutionStatus;
    auto* buffer = [queue commandBufferWithDescriptor:policy];
    require(buffer && buffer.retainedReferences, "descriptor default must retain references");
    auto* encoder = [buffer renderCommandEncoderWithDescriptor:renderPass(texture)];
    MTLDrawPrimitivesIndirectArguments args{3, 1, 0, 0};
    auto* indirect = [queue.device newBufferWithBytes:&args length:sizeof(args) options:shared];
    require(encoder && indirect, "create the labeled render fixtures");
    encoder.label = @"dm11 nested";
    [encoder pushDebugGroup:@"A"];
    [encoder pushDebugGroup:@"B"];
    [encoder popDebugGroup];
    // A draw the encoder does not answer (the mesh indirect draw; the plain indirect draws
    // are dm-114's).
    const SEL invalid = @selector(drawMeshThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerObjectThreadgroup:threadsPerMeshThreadgroup:);
    require(![encoder respondsToSelector:invalid], "the mesh indirect draw must enter selector forwarding");
    [encoder drawMeshThreadgroupsWithIndirectBuffer:indirect indirectBufferOffset:0
            threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder endEncoding];
    [buffer commit];
    [buffer waitUntilCompleted];
    require(buffer.status == MTLCommandBufferStatusError && buffer.error &&
            [buffer.error.domain isEqualToString:MTLCommandBufferErrorDomain],
            "invalid encoder argument must fail the buffer with a command-buffer error");
    auto* reported = buffer.error.userInfo[MTLCommandBufferEncoderInfoErrorKey];
    require([reported isKindOfClass:NSArray.class] && [(NSArray*)reported count] == 1,
            "requested options must report the one encoder in recorded order");
    id firstReported = [(NSArray*)reported firstObject];
    require([firstReported conformsToProtocol:@protocol(MTLCommandBufferEncoderInfo)], "encoder info entry");
    id<MTLCommandBufferEncoderInfo> entry = firstReported;
    require([entry.label isEqualToString:@"dm11 nested"], "encoder info must carry the recorded label");
    require([entry.debugSignposts containsObject:@"A"] && ![entry.debugSignposts containsObject:@"B"],
            "the still-open group A must be reported and the popped group B must not leak");
    require(entry.errorState == MTLCommandEncoderErrorStateFaulted,
            "the encoder that caused the error must be faulted");

    // The next buffer starts with an empty log: group A cannot leak into it.
    auto* next = [queue commandBufferWithDescriptor:policy];
    auto* nextEncoder = [next renderCommandEncoderWithDescriptor:renderPass(texture)];
    require(nextEncoder, "create the second labeled render encoder");
    nextEncoder.label = @"dm11 second";
    // The report carries the groups still open on the encoder: Z stays open here,
    // exactly as A stays open on the first buffer (the popped B is not reported).
    [nextEncoder pushDebugGroup:@"Z"];
    [nextEncoder drawMeshThreadgroupsWithIndirectBuffer:indirect indirectBufferOffset:0
            threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
    [nextEncoder endEncoding];
    [next commit];
    [next waitUntilCompleted];
    require(next.status == MTLCommandBufferStatusError && next.error,
            "second buffer must fail on its own invalid argument");
    auto* nextReported = next.error.userInfo[MTLCommandBufferEncoderInfoErrorKey];
    require([nextReported isKindOfClass:NSArray.class] && [(NSArray*)nextReported count] == 1,
            "second buffer reports its own encoder");
    id secondReported = [(NSArray*)nextReported firstObject];
    id<MTLCommandBufferEncoderInfo> secondEntry = secondReported;
    require([secondEntry.label isEqualToString:@"dm11 second"] && [secondEntry.debugSignposts containsObject:@"Z"] &&
            ![secondEntry.debugSignposts containsObject:@"A"],
            "the first buffer's log must not leak into the next buffer");

    // Retention modes round-trip through every factory.
    auto* retained = [queue commandBuffer];
    require(retained.retainedReferences, "default command buffer must retain references");
    auto* unretained = [queue commandBufferWithUnretainedReferences];
    require(!unretained.retainedReferences, "unretained factory must report NO");
    policy.retainedReferences = NO;
    auto* viaDescriptor = [queue commandBufferWithDescriptor:policy];
    require(!viaDescriptor.retainedReferences, "descriptor retention mode must round-trip");
    policy.retainedReferences = YES;
    auto* retainedAgain = [queue commandBufferWithDescriptor:policy];
    require(retainedAgain.retainedReferences, "descriptor retention YES must round-trip");

    // Unretained mode keeps the essential GPU storage alive from commit to completion.
    auto* dest = [device newBufferWithLength:64 options:shared];
    memset(dest.contents, 0, 64);
    auto* work = [queue commandBufferWithUnretainedReferences];
    auto* blit = [work blitCommandEncoder];
    require(blit, "create the unretained blit encoder");
    [blit fillBuffer:dest range:NSMakeRange(0, 64) value:0x5a];
    [blit endEncoding];
    uint8_t* probe = static_cast<uint8_t*>(dest.contents);
    __strong id<MTLBuffer> caller = dest;
    [work commit];
    caller = nil; // the command buffer's internal lease must keep the GPU storage alive
    [work waitUntilCompleted];
    require(work.status == MTLCommandBufferStatusCompleted && !work.error && probe[0] == 0x5a && probe[63] == 0x5a,
            "unretained mode lost GPU storage before completion");
}

// Group 2: a max-count-1 queue holds its second admission without blocking the device worker;
// unrelated queues complete while the held buffer parks, and the admission resumes on release.
void heldAdmissionResumes(id<MTLDevice> device, BOOL retainedMode)
{
    auto* queue = [device newCommandQueueWithMaxCommandBufferCount:1];
    require(queue, "create the max-count-1 queue");
    auto* event = [device newSharedEvent];
    auto* held = retainedMode ? [queue commandBuffer] : [queue commandBufferWithUnretainedReferences];
    require(held && held.retainedReferences == retainedMode, "held buffer retention mode");
    [held encodeWaitForEvent:event value:1];
    [held commit];

    // Unrelated work proceeds: the parked buffer never blocks the shared device worker.
    auto* other = [[device newCommandQueue] commandBuffer];
    auto* scratch = [device newBufferWithLength:16 options:shared];
    auto* otherBlit = [other blitCommandEncoder];
    require(other && scratch && otherBlit, "create the unrelated progress fixture");
    [otherBlit fillBuffer:scratch range:NSMakeRange(0, 16) value:0x11];
    [otherBlit endEncoding];
    [other commit];
    finish(other);
    require(held.status == MTLCommandBufferStatusScheduled, "held buffer did not stay pending");

    __block id<MTLCommandBuffer> resumed = nil;
    auto* acquired = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        resumed = retainedMode ? [queue commandBuffer] : [queue commandBufferWithUnretainedReferences];
        dispatch_semaphore_signal(acquired);
    });
    require(dispatch_semaphore_wait(acquired, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC)) != 0,
            "the second admission must stay pending while the credit is held");

    event.signaledValue = 1;
    [held waitUntilCompleted];
    require(held.status == MTLCommandBufferStatusCompleted && !held.error,
            "held buffer did not complete on release");
    require(dispatch_semaphore_wait(acquired, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0 && resumed &&
            resumed.retainedReferences == retainedMode,
            "the pending admission did not resume with its retention mode after the credit returned");
    [resumed commit];
    finish(resumed);
}

// Group 3 accounting shared by both variants: a held fence and one queued successor each fire
// exactly one terminal callback and refund exactly one credit; a further acquisition stays
// pending, proving no stale completion refunded an extra credit.
void refundAccounting(id<MTLCommandQueue> queue, id<MTLCommandBuffer> held, id<MTLCommandBuffer> successor,
                      const std::shared_ptr<std::atomic<unsigned>>& heldCompletions,
                      const std::shared_ptr<std::atomic<unsigned>>& successorCompletions,
                      MTLCommandBufferStatus want)
{
    [held waitUntilCompleted];
    [successor waitUntilCompleted];
    require(held.status == want && successor.status == want &&
            (want == MTLCommandBufferStatusCompleted || (held.error && successor.error)),
            "held fence and queued successor did not reach their terminal state");
    awaitCompletions(heldCompletions, successorCompletions);
    require(heldCompletions->load() == 1 && successorCompletions->load() == 1,
            "each command must fire exactly one terminal callback");
    auto* firstRefund = [queue commandBuffer];
    auto* secondRefund = [queue commandBuffer];
    require(firstRefund && secondRefund, "both terminal commands must return exactly one credit");
    __block id<MTLCommandBuffer> extra = nil;
    auto* probed = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        extra = [queue commandBuffer];
        dispatch_semaphore_signal(probed);
    });
    require(dispatch_semaphore_wait(probed, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC)) != 0,
            "a stale completion must not refund an extra credit");
    require(heldCompletions->load() == 1 && successorCompletions->load() == 1,
            "the stale completion must not fire another terminal callback");
}

// Group 3, loss variant (+loss): the terminal loss wakes the held fence and the queued successor;
// both fail once, and the stale event signal afterwards refunds nothing and calls nothing again.
void lossRefundsOnce(id<MTLDevice> device)
{
    auto* queue = [device newCommandQueueWithMaxCommandBufferCount:2];
    auto* event = [device newSharedEvent];
    auto* held = [queue commandBuffer];
    [held encodeWaitForEvent:event value:1];
    [held commit];
    auto* successor = [queue commandBuffer];
    require(held && successor, "acquire the held fence and its queued successor");
    auto heldCompletions = std::make_shared<std::atomic<unsigned>>(0);
    auto successorCompletions = std::make_shared<std::atomic<unsigned>>(0);
    [held addCompletedHandler:^(id<MTLCommandBuffer> completed) { heldCompletions->fetch_add(1); }];
    [successor addCompletedHandler:^(id<MTLCommandBuffer> completed) { successorCompletions->fetch_add(1); }];
    [successor commit];
    // dm05's idiom: one unrelated completion lets the worker park the held fence.
    finish([[device newCommandQueue] commandBuffer]);
    require(held.status == MTLCommandBufferStatusScheduled && successor.status == MTLCommandBufferStatusCommitted,
            "loss fixture did not suspend the queue behind the successor");
    require(dmLoseConnection && dmLoseConnection() && !dmLoseConnection(),
            "notify terminal host loss exactly once");
    // The mock learns of the loss only from a failed wire call, and this scenario released
    // the hold gate for its earlier groups. Submit one more blit that the interposer now
    // answers Offline: the transport latches the device and wakes every parked command.
    auto* scratch = [device newBufferWithLength:16 options:shared];
    auto* triggerQueue = [device newCommandQueue];
    auto* trigger = [triggerQueue commandBuffer];
    auto* triggerBlit = [trigger blitCommandEncoder];
    require(scratch && trigger && triggerBlit, "create the loss trigger fixture");
    [triggerBlit fillBuffer:scratch range:NSMakeRange(0, 16) value:0x22];
    [triggerBlit endEncoding];
    [trigger commit];
    [trigger waitUntilCompleted];
    require(trigger.status == MTLCommandBufferStatusError && trigger.error,
            "the loss trigger must fail on the offline submission");
    refundAccounting(queue, held, successor, heldCompletions, successorCompletions,
                     MTLCommandBufferStatusError);
    event.signaledValue = 1; // a stale completion after the loss
}

// Group 3, plain variant: the same once-only accounting with the event release instead of loss.
void releaseRefundsOnce(id<MTLDevice> device)
{
    auto* queue = [device newCommandQueueWithMaxCommandBufferCount:2];
    auto* event = [device newSharedEvent];
    auto* held = [queue commandBuffer];
    [held encodeWaitForEvent:event value:1];
    [held commit];
    auto* successor = [queue commandBuffer];
    require(held && successor, "acquire the held fence and its queued successor");
    auto heldCompletions = std::make_shared<std::atomic<unsigned>>(0);
    auto successorCompletions = std::make_shared<std::atomic<unsigned>>(0);
    [held addCompletedHandler:^(id<MTLCommandBuffer> completed) { heldCompletions->fetch_add(1); }];
    [successor addCompletedHandler:^(id<MTLCommandBuffer> completed) { successorCompletions->fetch_add(1); }];
    [successor commit];
    // dm05's idiom: one unrelated completion lets the worker park the held fence.
    finish([[device newCommandQueue] commandBuffer]);
    require(held.status == MTLCommandBufferStatusScheduled && successor.status == MTLCommandBufferStatusCommitted,
            "fixture did not suspend the queue behind the successor");
    event.signaledValue = 1;
    refundAccounting(queue, held, successor, heldCompletions, successorCompletions,
                     MTLCommandBufferStatusCompleted);
}

} // namespace dm23Fixture

static void dm23(id<MTLDevice> device, char** argv)
{
    using namespace dm23Fixture;
    auto* queue = [device newCommandQueue];
    auto* command = [queue commandBuffer];
    require(queue && command, "create Direct host queue and command buffer");
    finish(command);
    const std::string_view name = argv[5];
    if (name.ends_with("+loss")) {
        // The hold_fence gate parks every retirement behind the host; this scenario tests
        // the loss wake-up, not the hold, so release the gate once for the whole run.
        symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence")();
    }
    descriptorCreditsAndLabels(device);
    heldAdmissionResumes(device, YES);
    heldAdmissionResumes(device, NO);
    if (name.ends_with("+loss"))
        withinTwoSeconds(^{ dm23Fixture::lossRefundsOnce(device); });
    else
        releaseRefundsOnce(device);
    puts("Direct queues admitted by descriptor credit, reported requested encoder status and refunded once");
}