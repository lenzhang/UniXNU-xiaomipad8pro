/* SPDX-License-Identifier: MIT */
// dm-242: waitUntilScheduled finishes a write to a non-drawable CPU-readable shared IOSurface that has no
// presentation. With the fake GPU fence held (+hold), a plain surface writer blocks until completion;
// a non-surface writer, a present and a drawable flip (WindowServer's drawable surfaces) return at scheduled.
// Releasing the fence lets the surface writer return with its pixels stored. No caller or env switch:
// the structural surface decides. Regression for sqlsec/Snapdragon-Hackintosh 2c65cff6.
// DM_DEFAULT_MODES: +hold

namespace dm242Fixture {

id<MTLTexture> wrapSurface(id<MTLDevice> device, IOSurfaceRef surface, bool drawable = false)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:64 height:64 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    if (drawable) {
        const SEL setDrawable = sel_registerName("setIsDrawable:");
        require([desc respondsToSelector:setDrawable], "dm242 descriptor isDrawable setter");
        ((void (*)(id, SEL, BOOL))objc_msgSend)(desc, setDrawable, YES);
    }
    auto texture = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
    require(texture != nil, "dm242 wrap IOSurface");
    return texture;
}

void encodeDrawPass(id<MTLCommandBuffer> commands, id<MTLTexture> target,
                    id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vertex, unsigned step)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.4, double(step % 8u) / 8.0, 1.0);
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    require(encoder != nil, "dm242 render encoder");
    [encoder setRenderPipelineState:pipeline];
    [encoder setVertexBuffer:vertex offset:0 atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
}

id<MTLDrawable> makeTestDrawable(const std::shared_ptr<std::atomic<unsigned>>& presented)
{
    static std::mutex hookMutex;
    static std::weak_ptr<std::atomic<unsigned>> activeCounter;
    {
        std::lock_guard lock(hookMutex);
        activeCounter = presented;
    }
    static Class cls = []() -> Class {
        Class c = objc_allocateClassPair(NSObject.class, "DM242Drawable", 0);
        require(c != Nil, "dm242 allocate drawable class");
        IMP presentImp = imp_implementationWithBlock(^(id) {
            std::shared_ptr<std::atomic<unsigned>> counter;
            {
                std::lock_guard lock(hookMutex);
                counter = activeCounter.lock();
            }
            if (counter)
                counter->fetch_add(1, std::memory_order_release);
        });
        require(class_addMethod(c, @selector(present), presentImp, "v@:"), "dm242 add present method");
        objc_registerClassPair(c);
        return c;
    }();
    return (id<MTLDrawable>)[cls new];
}

} // namespace dm242Fixture

static void dm242(id<MTLDevice> device, char** argv)
{
    const bool hold = argv[5] && std::string_view(argv[5]).ends_with("+hold");
    auto shaders = library(device, argv[2]);
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto queue = [device newCommandQueue];
    const PixelSurface surface(64, 64, false);
    auto target = dm242Fixture::wrapSurface(device, surface.surface);
    auto drawableTarget = dm242Fixture::wrapSurface(device, surface.surface, true);
    require(pipeline && vertex && queue && target && drawableTarget, "dm242 setup");

    if (!hold) {
        auto commands = [queue commandBuffer];
        dm242Fixture::encodeDrawPass(commands, target, pipeline, vertex, 0);
        [commands commit];
        [commands waitUntilScheduled];
        require(commands.status == MTLCommandBufferStatusCompleted && !commands.error,
                "dm242 native non-drawable surface wait completes");
        puts("dm-242: non-drawable surface wait completed");
        return;
    }

    auto waitForFence = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    auto releaseFence = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    std::shared_ptr<void> releaseOnExit(nullptr, [=](void*) { releaseFence(); });
    const auto before = readStats();

    // A plain writer from this executable: no QuartzCore image, no caller allowlist, no env switch.
    auto cg = [queue commandBuffer];
    dm242Fixture::encodeDrawPass(cg, target, pipeline, vertex, 1);
    [cg commit];
    auto cgReturned = std::make_shared<std::atomic<bool>>(false);
    std::thread cgThread([cg, cgReturned] {
        @autoreleasepool {
            [cg waitUntilScheduled];
            cgReturned->store(true, std::memory_order_release);
        }
    });
    require(waitForFence(), "dm242 surface write reached its held fence");
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    require(!cgReturned->load(std::memory_order_acquire) && cg.status == MTLCommandBufferStatusScheduled,
            "dm242 non-drawable surface wait returned at scheduled instead of completion");

    // A private texture write has no CPU-readable IOSurface and keeps scheduled semantics.
    auto* privateDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                           width:64 height:64 mipmapped:NO];
    privateDesc.storageMode = MTLStorageModePrivate;
    privateDesc.usage = MTLTextureUsageRenderTarget;
    auto privateTarget = [device newTextureWithDescriptor:privateDesc];
    auto nonSurface = [queue commandBuffer];
    dm242Fixture::encodeDrawPass(nonSurface, privateTarget, pipeline, vertex, 3);
    [nonSurface commit];
    auto nonSurfaceReturned = dispatch_semaphore_create(0);
    std::thread nonSurfaceThread([nonSurface, nonSurfaceReturned] {
        @autoreleasepool {
            [nonSurface waitUntilScheduled];
            dispatch_semaphore_signal(nonSurfaceReturned);
        }
    });
    require(dispatch_semaphore_wait(nonSurfaceReturned, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0 &&
                nonSurface.status == MTLCommandBufferStatusScheduled,
            "dm242 non-surface writer waited for completion");

    // A present is a scheduled hand-off even when it writes a non-drawable surface.
    auto presented = std::make_shared<std::atomic<unsigned>>(0);
    auto drawable = dm242Fixture::makeTestDrawable(presented);
    auto present = [queue commandBuffer];
    dm242Fixture::encodeDrawPass(present, target, pipeline, vertex, 4);
    [present presentDrawable:drawable];
    [present commit];
    [present waitUntilScheduled];
    require(present.status == MTLCommandBufferStatusScheduled,
            "dm242 drawable presenter waited for completion");

    // A WindowServer drawable flip writes a drawable surface without a present: it stays scheduled,
    // with no process-name check involved.
    auto flip = [queue commandBuffer];
    dm242Fixture::encodeDrawPass(flip, drawableTarget, pipeline, vertex, 5);
    [flip commit];
    const std::string program = getprogname();
    setprogname("WindowServer");
    [flip waitUntilScheduled];
    setprogname(program.c_str());
    require(flip.status == MTLCommandBufferStatusScheduled,
            "dm242 WindowServer drawable flip waited for completion");
    require(!cgReturned->load(std::memory_order_acquire) && readStats().retired == before.retired,
            "dm242 a control released the surface wait or retired the held GPU work");

    releaseOnExit.reset();
    cgThread.join();
    nonSurfaceThread.join();
    for (id<MTLCommandBuffer> commands : @[cg, nonSurface, present, flip]) {
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusCompleted && !commands.error,
                "dm242 completion after the fence release");
    }
    require(cgReturned->load(std::memory_order_acquire) && presented->load() == 1,
            "dm242 plain surface writer returned after completion and the present ran once");
    require(IOSurfaceLock(surface.surface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess,
            "dm242 lock completed surface");
    const auto pixel = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surface.surface))[0];
    IOSurfaceUnlock(surface.surface, kIOSurfaceLockReadOnly, nullptr);
    printf("dm-242: completed first BGRA byte=%u retired=%u\n", pixel, readStats().retired - before.retired);
    require(readStats().retired > before.retired, "dm242 the held GPU work retired before the surface read");
    puts("dm-242: non-drawable surface waits for _done; non-surface, present and drawable waits stay scheduled");
}
