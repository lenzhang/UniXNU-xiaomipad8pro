/* SPDX-License-Identifier: MIT */
// dm-222: the Metal 4 queue over time. A hundred commits from two allocators and one command buffer, some of them
// broken: every commit answers once, in order, with its own error, and nothing of it stays. An allocator reset, a command
// buffer begun again and everything the app let go of while the GPU has not run the commit yet. Queue events between two
// queues. Two drawables of one layer in flight for a hundred frames.
// Before: the device had no Metal 4 queue.

#import <QuartzCore/CAMetalLayer.h>

namespace dm222Fixture {
API_AVAILABLE_BEGIN(macos(26.0))

bool wait(dispatch_semaphore_t semaphore, unsigned seconds = 20)
{
    return !dispatch_semaphore_wait(semaphore, dispatch_time(DISPATCH_TIME_NOW, seconds * NSEC_PER_SEC));
}

template <class Condition>
bool settles(Condition&& condition)
{
    for (int i = 0; i < 1000 && !condition(); ++i)
        usleep(2000);
    return condition();
}

API_AVAILABLE_END
} // namespace dm222Fixture

static void dm222(id<MTLDevice> device, char** argv)
{
    using namespace dm222Fixture;
    using namespace dm221Fixture;
    if (@available(macOS 26.0, *)) {
    require([device respondsToSelector:@selector(newMTL4CommandQueue)] && [device newMTL4CommandQueue] != nil,
            "dm222 the device makes a Metal 4 queue");
    auto shaders = library(device, argv[2]);
    auto flat = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto* targetDescriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:64 height:64 mipmapped:NO];
    targetDescriptor.usage = MTLTextureUsageRenderTarget;
    targetDescriptor.storageMode = MTLStorageModePrivate;
    auto target = [device newTextureWithDescriptor:targetDescriptor];
    const auto passOn = [](id<MTLTexture> texture) {
        auto* pass = [MTL4RenderPassDescriptor new];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        return pass;
    };
    const auto draw = [&](id<MTL4CommandBuffer> buffer, id<MTLTexture> texture, id<MTL4ArgumentTable> bindings, NSUInteger count) {
        auto encoder = [buffer renderCommandEncoderWithDescriptor:passOn(texture)];
        [encoder setRenderPipelineState:flat];
        [encoder setArgumentTable:bindings atStages:MTLRenderStageVertex];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:count];
        [encoder endEncoding];
    };
    const auto drawnSince = [](size_t start) {
        std::vector<uint32_t> counts;
        for (const auto& packet : dm195Fixture::draws(start))
            counts.push_back(packet.count);
        return counts;
    };

    // --- A hundred commits.
    @autoreleasepool {
        auto feedbackQueue = dispatch_queue_create("dm222.feedback", DISPATCH_QUEUE_SERIAL);
        static char mark;
        dispatch_queue_set_specific(feedbackQueue, &mark, &mark, nullptr);
        auto* descriptor = [MTL4CommandQueueDescriptor new];
        descriptor.label = @"dm222";
        descriptor.feedbackQueue = feedbackQueue;
        CFRetain((__bridge CFTypeRef)feedbackQueue);   // the framework's descriptor releases what it did not retain
        NSError* error = nil;
        auto queue = [device newMTL4CommandQueueWithDescriptor:descriptor error:&error];
        require(queue != nil && !error && [queue.label isEqualToString:@"dm222"], "dm222 a queue with a descriptor");
        auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
        auto bindings = table(device, 1, 0, 0);
        [bindings setAddress:vertex.gpuAddress atIndex:0];
        id<MTL4CommandAllocator> allocators[] = {[device newCommandAllocator], [device newCommandAllocator]};
        id<MTL4CommandBuffer> buffer = [device newCommandBuffer];
        auto* options = [MTL4CommitOptions new];   // one object for all: its handlers go with each commit
        struct Log { std::mutex mutex; std::vector<std::pair<unsigned, bool>> seen; bool elsewhere = false; };
        auto log = std::make_shared<Log>();
        std::vector<std::pair<unsigned, bool>> expected;
        uint64_t used = 0;
        DirectHostStats warm{};
        const size_t start = dm05Fixture::readTrace().size();
        for (unsigned i = 0; i < 100; ++i) @autoreleasepool {
            auto allocator = allocators[i & 1];
            [allocator reset];
            require(allocator.allocatedSize == 0, "dm222 a reset allocator holds nothing");
            [buffer beginCommandBufferWithAllocator:allocator];
            const bool broken = i % 10 == 7;
            draw(buffer, target, bindings, 3);
            if (broken)
                draw(buffer, target, nil, 3), [[buffer computeCommandEncoder] setLabel:@"never ended"];
            [buffer endCommandBuffer];
            used = std::max(used, uint64_t(allocator.allocatedSize));
            [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
                std::lock_guard lock(log->mutex);
                log->seen.emplace_back(i, feedback.error != nil);
                log->elsewhere |= dispatch_get_specific(&mark) != &mark;
            }];
            if (i % 5 == 0)
                [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
                    std::lock_guard lock(log->mutex);
                    log->seen.emplace_back(1000 + i, feedback.error != nil);
                }];
            expected.emplace_back(i, broken);
            if (i % 5 == 0)
                expected.emplace_back(1000 + i, broken);
            [queue commit:&buffer count:1 options:options];
            if (i == 19) {
                require(settles([&] { std::lock_guard lock(log->mutex); return log->seen.size() == expected.size(); }),
                        "dm222 the first commits answer");
                warm = readStats();
            }
        }
        require(settles([&] { std::lock_guard lock(log->mutex); return log->seen.size() >= expected.size(); }),
                "dm222 every commit answers");
        usleep(20000);
        std::lock_guard lock(log->mutex);
        require(log->seen == expected, "dm222 each commit answers once, in order, with its own error");
        require(!log->elsewhere, "dm222 feedback arrives on the queue the descriptor names");
        require(used > 0, "dm222 an allocator tells what its command buffer took");
        require(drawnSince(start).size() == 90, "dm222 every whole commit drew, and no broken one");
        const auto after = readStats();
        require(settles([&] { const auto now = readStats(); return now.liveBOs <= warm.liveBOs + 2 && now.liveBytes <= warm.liveBytes + (2u << 20); }),
                ("dm222 memory grows with commits: BOs " + std::to_string(warm.liveBOs) + " -> " + std::to_string(after.liveBOs)).c_str());
        require(queue.device == device && ((id (*)(id, SEL))objc_msgSend)(queue, sel_registerName("lastCommittedCommandBuffer")) == buffer,
                "dm222 the queue knows its last command buffer");
    }

    // --- The app lets go of everything while the commit waits for an event.
    {
        auto queue = [device newMTL4CommandQueue];
        auto gate = [device newSharedEvent];
        auto done = dispatch_semaphore_create(0);
        __block NSError* failure = nil;
        auto allocator = [device newCommandAllocator];
        auto buffer = [device newCommandBuffer];
        __weak id<MTLBuffer> weakVertex;
        __weak id<MTL4ArgumentTable> weakTable;
        __weak id<MTLRenderPipelineState> weakPipeline;
        const size_t start = dm05Fixture::readTrace().size();
        const uint64_t failed = failures();
        [queue waitForEvent:gate value:1];
        @autoreleasepool {
            auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
            auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
            auto bindings = table(device, 1, 0, 0);
            [bindings setAddress:vertex.gpuAddress atIndex:0];
            [buffer beginCommandBufferWithAllocator:allocator];
            auto encoder = [buffer renderCommandEncoderWithDescriptor:passOn(target)];
            [encoder setRenderPipelineState:pipeline];
            [encoder setArgumentTable:bindings atStages:MTLRenderStageVertex];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [bindings setAddress:0 atIndex:0];   // the draw has read the table
            [encoder endEncoding];
            [buffer endCommandBuffer];
            weakVertex = vertex;
            weakTable = bindings;
            weakPipeline = pipeline;
            auto* options = [MTL4CommitOptions new];
            [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
                failure = feedback.error;
                dispatch_semaphore_signal(done);
            }];
            [queue commit:&buffer count:1 options:options];
        }
        // The allocator and the command buffer are free for the next frame at once.
        [allocator reset];
        for (int i = 0; i < 3; ++i) {
            [buffer beginCommandBufferWithAllocator:allocator];
            [buffer endCommandBuffer];
        }
        require(!weakTable, "dm222 nothing keeps an argument table");
        require(weakVertex != nil && weakPipeline != nil, "dm222 a waiting commit keeps what its draws read");
        require(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) != 0 &&
                drawnSince(start).empty(), "dm222 the commit waits for the queue's event");
        gate.signaledValue = 1;
        require(wait(done) && !failure, "dm222 the commit runs after the event");
        require(drawnSince(start) == std::vector<uint32_t>{3} && failures() == failed, "dm222 with its vertices");
        require(settles([&] { return !weakVertex && !weakPipeline; }), "dm222 a finished commit keeps nothing");
    }

    // --- Two queues: one signals, the other waits, and is committed first.
    {
        auto producer = [device newMTL4CommandQueue], consumer = [device newMTL4CommandQueue];
        auto event = [device newSharedEvent];
        auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
        auto bindings = table(device, 1, 0, 0);
        [bindings setAddress:vertex.gpuAddress atIndex:0];
        const auto encoded = [&](NSUInteger count) {
            auto buffer = [device newCommandBuffer];
            [buffer beginCommandBufferWithAllocator:[device newCommandAllocator]];
            draw(buffer, target, bindings, count);
            [buffer endCommandBuffer];
            return buffer;
        };
        const size_t start = dm05Fixture::readTrace().size();
        auto done = dispatch_semaphore_create(0);
        auto* options = [MTL4CommitOptions new];
        [options addFeedbackHandler:^(id<MTL4CommitFeedback>) { dispatch_semaphore_signal(done); }];
        id<MTL4CommandBuffer> second = encoded(2), first = encoded(1);
        [consumer waitForEvent:event value:5];
        [consumer commit:&second count:1 options:options];
        usleep(50000);
        require(drawnSince(start).empty(), "dm222 the consumer waits");
        [producer commit:&first count:1];
        [producer signalEvent:event value:5];
        require(wait(done) && drawnSince(start) == std::vector<uint32_t>{1, 2} && event.signaledValue == 5,
                "dm222 the producer's work comes first");
    }

    // --- A drawable's present comes to the queue as a block (-[CAMetalDrawable present] calls commitBlock:, observed on
    // macOS 27.2): it runs once, behind the work before it and not before that is with the GPU.
    {
        auto queue = [device newMTL4CommandQueue];
        auto gate = [device newSharedEvent];
        auto ran = std::make_shared<std::atomic<unsigned>>(0u);
        auto done = dispatch_semaphore_create(0);
        auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
        auto bindings = table(device, 1, 0, 0);
        [bindings setAddress:vertex.gpuAddress atIndex:0];
        id<MTL4CommandBuffer> buffer = [device newCommandBuffer];
        [buffer beginCommandBufferWithAllocator:[device newCommandAllocator]];
        draw(buffer, target, bindings, 3);
        [buffer endCommandBuffer];
        const size_t start = dm05Fixture::readTrace().size();
        [queue waitForEvent:gate value:1];
        [queue commit:&buffer count:1];
        __block size_t drawnBefore = 0;
        void (^present)(void) = ^{
            drawnBefore = drawnSince(start).size();
            ++*ran;
            dispatch_semaphore_signal(done);
        };
        ((void (*)(id, SEL, id))objc_msgSend)(queue, sel_registerName("commitBlock:"), present);
        usleep(50000);
        require(!*ran, "dm222 a present waits for the work before it");
        gate.signaledValue = 1;
        require(wait(done) && *ran == 1 && drawnBefore == 1, "dm222 a present runs once, behind that work");
    }

    // --- Two drawables of one layer at once, for a hundred frames.
    {
        auto* layer = [CAMetalLayer layer];
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.drawableSize = CGSizeMake(64, 64);
        layer.maximumDrawableCount = 3;
        layer.allowsNextDrawableTimeout = YES;
        auto queue = [device newMTL4CommandQueue];
        if ([layer respondsToSelector:@selector(residencySet)] && layer.residencySet)
            [queue addResidencySet:layer.residencySet];
        auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
        auto bindings = table(device, 1, 0, 0);
        [bindings setAddress:vertex.gpuAddress atIndex:0];
        id<MTL4CommandAllocator> allocators[] = {[device newCommandAllocator], [device newCommandAllocator]};
        id<MTL4CommandBuffer> buffers[] = {[device newCommandBuffer], [device newCommandBuffer]};
        const size_t start = dm05Fixture::readTrace().size();
        const uint64_t failed = failures();
        auto frames = std::make_shared<std::atomic<unsigned>>(0u);
        auto errors = std::make_shared<std::atomic<unsigned>>(0u);
        for (unsigned frame = 0; frame < 100; ++frame) @autoreleasepool {
            id<CAMetalDrawable> drawables[] = {[layer nextDrawable], [layer nextDrawable]};
            if (!drawables[0] || !drawables[1] || drawables[0].texture == drawables[1].texture)
                throw std::runtime_error("dm222 frame " + std::to_string(frame) + " has no two drawables");
            for (unsigned i = 0; i < 2; ++i) {
                [allocators[i] reset];
                [buffers[i] beginCommandBufferWithAllocator:allocators[i]];
                draw(buffers[i], drawables[i].texture, bindings, 1 + i);
                [buffers[i] endCommandBuffer];
                [queue waitForDrawable:drawables[i]];
            }
            auto* options = [MTL4CommitOptions new];
            [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
                ++*frames;
                if (feedback.error)
                    ++*errors;
            }];
            [queue commit:buffers count:2 options:options];
            for (id<CAMetalDrawable> drawable : drawables) {
                [queue signalDrawable:drawable];
                [drawable present];
            }
        }
        require(settles([&] { return *frames >= 100; }), "dm222 every frame answers");
        require(*frames == 100 && !*errors, "dm222 a frame answers once, without error");
        const auto counts = drawnSince(start);
        require(counts.size() == 200 && failures() == failed, "dm222 both drawables of every frame are drawn");
        for (size_t i = 0; i < counts.size(); ++i)
            require(counts[i] == 1 + (i & 1), "dm222 the frames' command buffers keep their order");
    }
    } else {
        throw std::runtime_error("dm222 needs macOS 26");
    }
}
