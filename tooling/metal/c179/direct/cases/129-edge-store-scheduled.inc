/* SPDX-License-Identifier: MIT */
// dm-129: a staged surface is stored back by a GPU copy job, not by the CPU after a fence wait. Staged here: a
// pitch of 9580, not a multiple of 64 (2394x42, cache-inhibited as dm-121); Maps' drawable is staged by its height. Scheduled therefore comes at submission: with the GPU fence held (+hold) waitUntilScheduled returns, three
// buffers run their scheduled handlers in commit order and none is retired. A consumer that takes the surface at
// scheduled (a present: WindowServer reads it under the kernel's per-surface fence) waits for the copy job and then
// sees the copied pixels, not bytes the CPU wrote after scheduled. Only the stored rows change. Completion comes
// after the fence. +loss: a GPU loss after scheduled is reported by completion as an error.
// DM_DEFAULT_MODES: +hold +loss

namespace dm129Fixture {

constexpr unsigned width = 2394, height = 42, row = width * 4, pitch = 9580;

struct Surface {
    Surface()
    {
        ref = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (__bridge NSString*)kIOSurfaceWidth: @(width), (__bridge NSString*)kIOSurfaceHeight: @(height),
            (__bridge NSString*)kIOSurfacePixelFormat: @(present::kFourccBgra8),
            (__bridge NSString*)kIOSurfaceBytesPerElement: @4, (__bridge NSString*)kIOSurfaceBytesPerRow: @(pitch),
            (__bridge NSString*)kIOSurfaceCacheMode: @(kIOSurfaceMapInhibitCache),
        });
        require(ref && IOSurfaceGetBytesPerRow(ref) == pitch, "dm129 cache-inhibited IOSurface");
        bytes = static_cast<volatile uint8_t*>(IOSurfaceGetBaseAddress(ref));
    }
    ~Surface() { if (ref) CFRelease(ref); }
    Surface(const Surface&) = delete;

    static uint8_t pattern(size_t at) { return uint8_t(at * 37 + (at >> 9)); }
    // Single bytes: aligned everywhere on Device memory.
    void fillPattern() { for (size_t i = 0; i < size_t(pitch) * height; ++i) bytes[i] = pattern(i); }
    void fill(uint8_t value) { for (size_t i = 0; i < size_t(pitch) * height; ++i) bytes[i] = value; }
    // The pass's rows hold the pattern again, the padding holds what the CPU last wrote.
    bool stored(uint8_t padding) const
    {
        for (size_t y = 0; y < height; ++y)
            for (size_t x = 0; x < pitch; ++x)
                if (bytes[y * pitch + x] != (x < row ? pattern(y * pitch + x) : padding))
                    return false;
        return true;
    }

    IOSurfaceRef ref = nullptr;
    volatile uint8_t* bytes = nullptr;
};

// Load and store: the staging copy is loaded from the surface (CPU, before the pass) and stored back by the GPU.
void encodeStaged(id<MTLDevice> device, id<MTLCommandBuffer> commands, const Surface& surface,
                  id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vertex)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    // Maps' drawable: a drawable surface keeps waitUntilScheduled at submission.
    const SEL setDrawable = sel_registerName("setIsDrawable:");
    require([desc respondsToSelector:setDrawable], "dm130 descriptor isDrawable setter");
    ((void (*)(id, SEL, BOOL))objc_msgSend)(desc, setDrawable, YES);
    auto target = [device newTextureWithDescriptor:desc iosurface:surface.ref plane:0];
    require(target != nil, "dm129 texture on the surface");
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:pipeline];
    [encoder setVertexBuffer:vertex offset:0 atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
}

// A plain pass on a private texture: no CPU copy, so a held fence does not stop its submission.
void encodePlain(id<MTLDevice> device, id<MTLCommandBuffer> commands, id<MTLRenderPipelineState> pipeline,
                 id<MTLBuffer> vertex)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:64 height:64 mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget;
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = [device newTextureWithDescriptor:desc];
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:pipeline];
    [encoder setVertexBuffer:vertex offset:0 atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
}

} // namespace dm129Fixture

static void dm129(id<MTLDevice> device, char** argv)
{
    using namespace dm129Fixture;
    const std::string_view mode = argv[5] ? argv[5] : "";
    const bool loss = mode.ends_with("+loss"), hold = loss || mode.ends_with("+hold");
    auto shaders = library(device, argv[2]);
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto queue = [device newCommandQueue];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    require(pipeline && queue && vertex, "dm129 setup");
    Surface surface;
    surface.fillPattern();

    if (!hold) {
        const auto before = readStats();
        auto commands = [queue commandBuffer];
        encodeStaged(device, commands, surface, pipeline, vertex);
        surface.fill(0xee); // After encoding, before commit: the pass loads these bytes.
        finish(commands);
        require(readStats().linearCopies > before.linearCopies, "dm129 the store is a GPU copy");
        for (size_t y = 0; y < height; ++y)
            for (size_t x = 0; x < pitch; ++x)
                require(surface.bytes[y * pitch + x] == 0xee, "dm129 the GPU copy returns the loaded rows unchanged");
        puts("dm-129: staged store is a GPU copy");
        return;
    }

    auto releaseFence = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    auto waitForFence = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    if (loss) {
        require(symbol<decltype(&dmHoldNextFence)>("dmHoldNextFence")(), "dm129 arm the one-fence loss fixture");
        auto commands = [queue commandBuffer];
        auto scheduled = std::make_shared<std::atomic<unsigned>>(0);
        auto handled = dispatch_semaphore_create(0);
        [commands addScheduledHandler:^(id<MTLCommandBuffer>) {
            scheduled->fetch_add(1);
            dispatch_semaphore_signal(handled);
        }];
        encodeStaged(device, commands, surface, pipeline, vertex);
        [commands commit];
        withinTwoSeconds(^{ [commands waitUntilScheduled]; });
        const auto status = commands.status;
        // The handler runs after the status turns scheduled: wait for it, the fence still held.
        require(dispatch_semaphore_wait(handled, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0,
                "dm129 the lost buffer's scheduled handler ran before the loss");
        require(waitForFence(), "dm129 the staged frame reached its fence");
        require(symbol<decltype(&dmNotifyVmLoss)>("dmNotifyVmLoss")(), "dm129 inject the VM loss");
        [commands waitUntilCompleted];
        printf("dm-129: loss status_at_scheduled=%d final=%d scheduled_handlers=%u\n", int(status),
               int(commands.status), scheduled->load());
        require(status == MTLCommandBufferStatusScheduled && scheduled->load() == 1,
                "dm129 the lost buffer was scheduled at submission");
        require(commands.status == MTLCommandBufferStatusError && commands.error != nil,
                "dm129 a loss after scheduled is reported by completion");
        puts("dm-129: an error after scheduled is carried by completion");
        return;
    }

    // Always open the fixture gate on an assertion failure.
    std::shared_ptr<void> releaseOnExit(nullptr, [=](void*) { releaseFence(); });
    const auto before = readStats();
    auto order = std::make_shared<std::vector<unsigned>>();
    auto orderLock = std::make_shared<std::mutex>();
    auto handled = dispatch_semaphore_create(0);
    auto consumed = dispatch_group_create();
    auto consumedBytes = std::make_shared<std::vector<uint8_t>>();
    const auto readQueue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    const auto ref = surface.ref;
    CFRetain(ref);
    std::array<id<MTLCommandBuffer>, 3> buffers;
    for (unsigned i = 0; i < buffers.size(); ++i) {
        auto commands = buffers[i] = [queue commandBuffer];
        [commands addScheduledHandler:^(id<MTLCommandBuffer>) {
            {
                std::lock_guard lock(*orderLock);
                order->push_back(i);
            }
            dispatch_semaphore_signal(handled);
        }];
        if (i == 0) {
            encodeStaged(device, commands, surface, pipeline, vertex);
            // The present: at scheduled, the compositor takes the surface.
            [commands addScheduledHandler:^(id<MTLCommandBuffer>) {
                dispatch_group_async(consumed, readQueue, ^{
                    if (IOSurfaceLock(ref, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
                        const auto* base = static_cast<const volatile uint8_t*>(IOSurfaceGetBaseAddress(ref));
                        consumedBytes->assign(pitch, 0);
                        for (size_t x = 0; x < pitch; ++x) (*consumedBytes)[x] = base[x];
                        IOSurfaceUnlock(ref, kIOSurfaceLockReadOnly, nullptr);
                    }
                    CFRelease(ref);
                });
            }];
        } else {
            encodePlain(device, commands, pipeline, vertex);
        }
    }
    const auto start = std::chrono::steady_clock::now();
    for (auto commands : buffers)
        [commands commit];
    withinTwoSeconds(^{ [buffers.back() waitUntilScheduled]; });
    const auto scheduledMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    // Handlers run after the status turns scheduled: wait for all three, the fence still held.
    bool handlersRan = true;
    for (unsigned i = 0; i < buffers.size(); ++i)
        handlersRan &= dispatch_semaphore_wait(handled, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0;
    const auto held = readStats();
    std::vector<unsigned> seen;
    {
        std::lock_guard lock(*orderLock);
        seen = *order;
    }
    bool allScheduled = true;
    for (auto commands : buffers)
        allScheduled &= commands.status == MTLCommandBufferStatusScheduled;
    printf("dm-129: scheduled_while_held=%d order=%zu:%u%u%u wait_until_scheduled_ms=%.2f retired_while_held=%u "
           "linear_copies=%u\n", allScheduled, seen.size(), seen.size() > 0 ? seen[0] : 9u,
           seen.size() > 1 ? seen[1] : 9u, seen.size() > 2 ? seen[2] : 9u, scheduledMs,
           held.retired - before.retired, held.linearCopies - before.linearCopies);
    require(waitForFence() && allScheduled && held.retired == before.retired,
            "dm129 waitUntilScheduled returns while the GPU fence is outstanding");
    require(handlersRan && seen == std::vector<unsigned>{0, 1, 2}, "dm129 scheduled handlers run in commit order");
    require(held.linearCopies > before.linearCopies, "dm129 the staged store was submitted as a GPU copy");
    require(dispatch_group_wait(consumed, dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_MSEC)) != 0 &&
            readStats().surfaceLockWaits == before.surfaceLockWaits + 1,
            "dm129 the consumer at scheduled waits for the copy job: it is the surface's declared writer");
    // Bytes the CPU writes after scheduled are not what the consumer gets: the copy comes later, from staging.
    surface.fill(0x77);
    releaseOnExit.reset();
    for (auto commands : buffers) {
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusCompleted && !commands.error,
                "dm129 completion follows the fence");
    }
    require(dispatch_group_wait(consumed, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0 &&
            consumedBytes->size() == pitch, "dm129 the consumer got the surface after the copy job");
    for (size_t x = 0; x < pitch; ++x)
        require((*consumedBytes)[x] == (x < row ? Surface::pattern(x) : 0x77),
                "dm129 the consumer sees the copied rows");
    require(surface.stored(0x77), "dm129 the GPU copy writes the stored rows and nothing else");

    // The effect line of the 10 s stats: the app's waitUntilScheduled calls and submission-to-scheduled times.
    using Effect = int (*)(char*, size_t);
    NSString* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
    std::unique_ptr<void, decltype(&dlclose)> plugin(
        dlopen(executable.fileSystemRepresentation, RTLD_NOLOAD | RTLD_NOW | RTLD_LOCAL), dlclose);
    const auto effect = plugin ? reinterpret_cast<Effect>(dlsym(plugin.get(), "piano_direct_schedule_effect")) : nullptr;
    require(effect != nullptr, "dm129 schedule effect counter");
    char line[512];
    effect(line, sizeof(line));
    unsigned long long waits = 0, submitted = 0, retires = 0;
    double submittedMax = -1;
    require(std::sscanf(line, "schedule_effect wait_until_scheduled n=%llu %*s %*s %*s submitted_to_scheduled n=%llu "
                              "%*s %*s max_ms=%lf submit_retires n=%llu", &waits, &submitted, &submittedMax,
                        &retires) == 4,
            "dm129 schedule effect line");
    printf("dm-129: %s\n", line);
    // Three buffers, each scheduled at its submission while the GPU fence was held, and no submit
    // waited for the GPU (a blocking retire inside execute would have sat on the held fence).
    require(waits >= 1 && submitted >= buffers.size() && submittedMax >= 0 && submittedMax < 1000 && retires == 0,
            "dm129 the effect counter saw the waits and the submissions, and no retire inside submit");
    puts("dm-129: scheduled at submission, completed after the fence, the surface ordered after the copy job");
}
