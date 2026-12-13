/* SPDX-License-Identifier: MIT */
// Included by the c179 Objective-C++ host harness. Commit in reverse behind
// an enqueue hole so every join decision has a deterministic set of inputs.
void adaptiveCase(id<MTLDevice> device, id<MTLLibrary> shaders, std::string_view scenario)
{
    auto queue = [device newCommandQueue];
    auto pipeline = [device newComputePipelineStateWithFunction:[shaders newFunctionWithName:@"generic_private"]
                                                         error:nil];
    require(pipeline != nil, "adaptive compute pipeline");
    auto event = [device newSharedEvent];
    auto callback = dispatch_semaphore_create(0);
    const bool split = scenario.starts_with("adaptive-split");
    const bool tasks = scenario == "adaptive-tasks";
    const bool ordered = scenario == "adaptive-handler-order";
    __block unsigned order = 0;
    const bool tail = scenario == "adaptive-tail5" || scenario == "adaptive-tail6";
    const bool depth = scenario.starts_with("adaptive-depth");
    const bool aggregate = scenario == "adaptive-total" || scenario == "adaptive-cross";
    const bool solo = scenario == "adaptive-solo" || scenario == "adaptive-poll-only";
    const unsigned count = tail ? unsigned(scenario.back() - '0') : (depth || ordered) ? 4 : aggregate ? 3 : solo ? 1 : 2;
    const bool tiny = scenario == "adaptive-auto" ||
                      scenario == "adaptive-always" || scenario == "adaptive-partial" ||
                      scenario == "adaptive-below" || scenario == "adaptive-override";
    const unsigned submits = split || tasks ? 3 : solo || tiny ? 1 : aggregate ? 2 : count;
    id<MTLCommandBuffer> commands[6];
    const auto before = readStats();
    unsigned launches = 0;
    for (unsigned i = 0; i < count; ++i) {
        auto cb = commands[i] = [queue commandBuffer];
        [cb enqueue];
        if (scenario == "adaptive-wait" && i == 1)
            [cb encodeWaitForEvent:event value:1];
        const bool first = i == 0;
        const bool many = first && (scenario == "adaptive-many" || scenario == "adaptive-always");
        const unsigned passes = first && split ? 17 : many ? 8 : first && (tasks || scenario == "adaptive-count" ||
                                 scenario == "adaptive-sum" || scenario == "adaptive-cap") ? 2 : 1;
        auto buffer = [device newBufferWithLength:1 << 20 options:shared];
        for (unsigned pass = 0; pass < passes; ++pass) {
            auto encoder = [cb computeCommandEncoder];
            [encoder setComputePipelineState:pipeline];
            [encoder setBuffer:buffer offset:0 atIndex:0];
            unsigned groups = 1;
            if (depth || (first && (scenario == "adaptive-large" || scenario == "adaptive-always" ||
                                   scenario == "adaptive-override")) || (!first && scenario == "adaptive-follower"))
                groups = 65536;
            if (first && scenario == "adaptive-below")
                groups = 65535;
            if (aggregate || (first && scenario == "adaptive-sum"))
                groups = scenario == "adaptive-cross" ? 33000 : 32768;
            if (first && scenario == "adaptive-indirect") {
                const uint32_t groupsXYZ[] = {1, 1, 1};
                auto indirect = [device newBufferWithBytes:groupsXYZ length:sizeof(groupsXYZ) options:shared];
                [encoder dispatchThreadgroupsWithIndirectBuffer:indirect indirectBufferOffset:0
                                         threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            } else if (first && scenario == "adaptive-local")
                [encoder dispatchThreadgroups:MTLSizeMake(16, 8, 8) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
            else if (first && scenario == "adaptive-threads")
                [encoder dispatchThreads:MTLSizeMake(128, 64, 8) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
            else if (first && scenario == "adaptive-partial")
                [encoder dispatchThreads:MTLSizeMake(4097, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            else
                [encoder dispatchThreadgroups:MTLSizeMake(groups, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [encoder endEncoding];
            ++launches;
            if (first && tasks && pass == 0)
                [cb encodeSignalEvent:event value:1];
        }
        if (first && scenario == "adaptive-blit") {
            auto blit = [cb blitCommandEncoder];
            [blit fillBuffer:buffer range:NSMakeRange(0, 16) value:9];
            [blit endEncoding];
        }
        if (ordered || tail)
            [cb addCompletedHandler:^(id<MTLCommandBuffer>) { order = order * 10 + i + 1; }];
        if (first && scenario == "adaptive-handler")
            [cb addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(callback); }];
        if (first && scenario == "adaptive-scheduled")
            [cb addScheduledHandler:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(callback); }];
        if (first && scenario == "adaptive-signal")
            [cb encodeSignalEvent:event value:1];
    }
    for (unsigned i = count; i > 1; --i)
        [commands[i - 1] commit];
    if (scenario == "adaptive-poll")
        require(commands[1].status == MTLCommandBufferStatusCommitted, "queued follower status");
    if (scenario == "adaptive-late")
        [commands[1] addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(callback); }];
    require(readStats().compute == before.compute, "crossed an enqueue hole");
    [commands[0] commit];
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto until = [&](auto ready) {
        while (!ready() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        require(ready(), "worker stalled without another commit");
    };
    if (scenario == "adaptive-signal")
        require([event waitUntilSignaledValue:1 timeoutMS:5000], "event did not signal independently");
    if (scenario == "adaptive-wait") {
        until([&] { return readStats().retired == before.retired + 1; });
        require(readStats().compute == before.compute + 1, "event wait executed too early");
        event.signaledValue = 1;
    }
    if (scenario == "adaptive-handler" || scenario == "adaptive-scheduled" || scenario == "adaptive-late")
        require(!dispatch_semaphore_wait(callback, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)),
                "callback needs an extra commit");
    if (scenario == "adaptive-poll-only")
        until([&] { return commands[0].status == MTLCommandBufferStatusCompleted; });
    // Do not call wait or inspect status until the worker has submitted on
    // its own. Either would deliberately suppress a still-possible join.
    const unsigned physical = launches + (scenario == "adaptive-partial");
    until([&] { return readStats().dispatches >= before.dispatches + physical; });
    for (unsigned i = 0; i < count; ++i) {
        [commands[i] waitUntilCompleted];
        require(commands[i].status == MTLCommandBufferStatusCompleted, "adaptive command completion");
    }
    if (tail)
        require(order == (count == 5 ? 12345 : 123456), "tail wait changed completion order");
    if (ordered)
        require(order == 1234, "forced mode changed completion order");
    const auto after = readStats();
    printf("adaptive submits=%u dispatches=%u waits=%u busy_retries=%u\n",
           after.compute - before.compute, after.dispatches - before.dispatches,
           after.waits - before.waits, after.busy - before.busy);
    require(after.compute == before.compute + submits && after.retired == before.retired + submits &&
            after.dispatches == before.dispatches + physical &&
            after.busy == before.busy + (scenario == "adaptive-depth4" ? 2 : 0),
            "unexpected adaptive submissions, retirements or busy retries");
    if (scenario == "adaptive-split-off" || scenario == "adaptive-split-window")
        require(after.waits == before.waits + (scenario == "adaptive-split-off" ? 2 : 1),
                "split command tail wait sharing");
    if (tail)
        require(after.waits == before.waits + 1 && after.dependencyBarriers == before.dependencyBarriers,
                "independent submissions must share one wait without joining streams");
    if (tiny || aggregate)
        require(after.dependencyBarriers > before.dependencyBarriers, "missing inter-command dependency");
}
