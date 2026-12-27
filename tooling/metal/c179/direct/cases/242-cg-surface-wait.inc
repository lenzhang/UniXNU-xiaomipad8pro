/* SPDX-License-Identifier: MIT */
// dm-242: QuartzCore's accelerated CGContext flush calls waitUntilScheduled and ImageIO then maps the
// IOSurface. Only that caller's non-drawable surface writer waits for _done. With the fake GPU fence held
// (+hold), a QuartzCore-image caller stays blocked while an ordinary surface writer, a non-surface writer,
// a present and WindowServer all retain their scheduled-at-submission behavior. Releasing the fence lets
// the CoreGraphics caller return after completion. Regression for sqlsec/Snapdragon-Hackintosh 2c65cff6.
// DM_DEFAULT_MODES: +hold

namespace dm242Fixture {

id<MTLTexture> wrapSurface(id<MTLDevice> device, IOSurfaceRef surface)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:64 height:64 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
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
    require(pipeline && vertex && queue && target, "dm242 setup");

    const char* fixturePath = std::getenv("DM242_QUARTZCORE_WAIT");
    require(fixturePath && *fixturePath, "dm242 QuartzCore caller fixture path");
    std::unique_ptr<void, decltype(&dlclose)> fixture(dlopen(fixturePath, RTLD_NOW | RTLD_LOCAL), dlclose);
    require(fixture != nullptr, dlerror());
    using QuartzWait = void (*)(id<MTLCommandBuffer>);
    const auto quartzWait = reinterpret_cast<QuartzWait>(dlsym(fixture.get(), "dm242QuartzCoreWaitUntilScheduled"));
    require(quartzWait != nullptr, "dm242 QuartzCore caller fixture symbol");

    if (!hold) {
        auto commands = [queue commandBuffer];
        dm242Fixture::encodeDrawPass(commands, target, pipeline, vertex, 0);
        [commands commit];
        quartzWait(commands);
        require(commands.status == MTLCommandBufferStatusCompleted && !commands.error,
                "dm242 native QuartzCore surface wait completes");
        puts("dm-242: QuartzCore surface wait completed");
        return;
    }

    auto waitForFence = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    auto releaseFence = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    std::shared_ptr<void> releaseOnExit(nullptr, [=](void*) { releaseFence(); });
    const auto before = readStats();

    auto cg = [queue commandBuffer];
    dm242Fixture::encodeDrawPass(cg, target, pipeline, vertex, 1);
    [cg commit];
    auto cgReturned = std::make_shared<std::atomic<bool>>(false);
    std::thread cgThread([cg, quartzWait, cgReturned] {
        @autoreleasepool {
            quartzWait(cg);
            cgReturned->store(true, std::memory_order_release);
        }
    });
    require(waitForFence(), "dm242 CoreGraphics render reached its held fence");
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    require(!cgReturned->load(std::memory_order_acquire) && cg.status == MTLCommandBufferStatusScheduled,
            "dm242 QuartzCore returned at scheduled instead of completion");

    // The same surface write from the test executable keeps ordinary waitUntilScheduled semantics.
    auto ordinary = [queue commandBuffer];
    dm242Fixture::encodeDrawPass(ordinary, target, pipeline, vertex, 2);
    [ordinary commit];
    [ordinary waitUntilScheduled];
    require(ordinary.status == MTLCommandBufferStatusScheduled,
            "dm242 ordinary IOSurface writer waited for the held fence");

    // QuartzCore calling for a command that writes no IOSurface is also unchanged.
    auto* privateDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                           width:64 height:64 mipmapped:NO];
    privateDesc.storageMode = MTLStorageModePrivate;
    privateDesc.usage = MTLTextureUsageRenderTarget;
    auto privateTarget = [device newTextureWithDescriptor:privateDesc];
    auto nonSurface = [queue commandBuffer];
    dm242Fixture::encodeDrawPass(nonSurface, privateTarget, pipeline, vertex, 3);
    [nonSurface commit];
    auto nonSurfaceReturned = dispatch_semaphore_create(0);
    std::thread nonSurfaceThread([nonSurface, quartzWait, nonSurfaceReturned] {
        @autoreleasepool {
            quartzWait(nonSurface);
            dispatch_semaphore_signal(nonSurfaceReturned);
        }
    });
    require(dispatch_semaphore_wait(nonSurfaceReturned, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0 &&
                nonSurface.status == MTLCommandBufferStatusScheduled,
            "dm242 QuartzCore non-surface writer waited for completion");

    // A present remains a scheduled hand-off even when QuartzCore makes the call.
    auto presented = std::make_shared<std::atomic<unsigned>>(0);
    auto drawable = dm242Fixture::makeTestDrawable(presented);
    auto present = [queue commandBuffer];
    dm242Fixture::encodeDrawPass(present, target, pipeline, vertex, 4);
    [present presentDrawable:drawable];
    [present commit];
    quartzWait(present);
    require(present.status == MTLCommandBufferStatusScheduled,
            "dm242 drawable presenter waited for completion");

    // WindowServer's CG/SkyLight fallback keeps its existing surface-fence contract.
    auto windowServer = [queue commandBuffer];
    dm242Fixture::encodeDrawPass(windowServer, target, pipeline, vertex, 5);
    [windowServer commit];
    const std::string program = getprogname();
    setprogname("WindowServer");
    quartzWait(windowServer);
    setprogname(program.c_str());
    require(windowServer.status == MTLCommandBufferStatusScheduled,
            "dm242 WindowServer surface writer waited for completion");
    require(!cgReturned->load(std::memory_order_acquire) && readStats().retired == before.retired,
            "dm242 a control released the CoreGraphics wait or retired the held GPU work");

    releaseOnExit.reset();
    cgThread.join();
    nonSurfaceThread.join();
    for (id<MTLCommandBuffer> commands : @[cg, ordinary, nonSurface, present, windowServer]) {
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusCompleted && !commands.error,
                "dm242 completion after the fence release");
    }
    require(cgReturned->load(std::memory_order_acquire) && presented->load() == 1,
            "dm242 CoreGraphics returned after completion and the present ran once");
    require(IOSurfaceLock(surface.surface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess,
            "dm242 lock completed surface");
    const auto pixel = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surface.surface))[0];
    IOSurfaceUnlock(surface.surface, kIOSurfaceLockReadOnly, nullptr);
    printf("dm-242: completed first BGRA byte=%u retired=%u\n", pixel, readStats().retired - before.retired);
    require(readStats().retired > before.retired, "dm242 the held GPU work retired before the surface read");
    puts("dm-242: QuartzCore waits for _done; app, non-surface, drawable and WindowServer waits stay scheduled");
}
