/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +loss +mixed

namespace importRecoveryFixture {

constexpr unsigned videoWidth = 3840, videoHeight = 2160;
constexpr size_t videoAllocation = 25073536; // pad1's x420 allocation, including plane padding.
constexpr size_t page = 4096;

IOSurfaceRef videoSurface()
{
    const auto plane = [](unsigned w, unsigned h, unsigned bpr, unsigned bpe, size_t offset, size_t bytes) {
        return @{(__bridge NSString*)kIOSurfacePlaneWidth: @(w),
                 (__bridge NSString*)kIOSurfacePlaneHeight: @(h),
                 (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(bpr),
                 (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @(bpe),
                 (__bridge NSString*)kIOSurfacePlaneOffset: @(offset),
                 (__bridge NSString*)kIOSurfacePlaneSize: @(bytes)};
    };
    constexpr size_t lumaOffset = 4096, lumaBytes = 7680u * videoHeight;
    constexpr size_t chromaOffset = lumaOffset + lumaBytes, chromaBytes = 7680u * (videoHeight / 2);
    auto properties = @{(__bridge NSString*)kIOSurfaceWidth: @(videoWidth),
                        (__bridge NSString*)kIOSurfaceHeight: @(videoHeight),
                        (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'x420'),
                        (__bridge NSString*)kIOSurfaceAllocSize: @(videoAllocation),
                        (__bridge NSString*)kIOSurfacePlaneInfo:
                            @[plane(videoWidth, videoHeight, 7680, 2, lumaOffset, lumaBytes),
                              plane(videoWidth / 2, videoHeight / 2, 7680, 4, chromaOffset, chromaBytes)]};
    auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    require(surface && IOSurfaceGetPlaneCount(surface) == 2 && IOSurfaceGetAllocSize(surface) == videoAllocation &&
            IOSurfaceGetBaseAddressOfPlane(surface, 0) && IOSurfaceGetBaseAddressOfPlane(surface, 1),
            "create the real two-plane 3840x2160 x420 IOSurface");
    return surface;
}

void videoDescriptors(MTLTextureDescriptor* __strong (&desc)[2], MTLTextureUsage usage = MTLTextureUsageShaderRead)
{
    for (unsigned i = 0; i < 2; ++i) {
        desc[i] = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:i ? MTLPixelFormatRG16Unorm : MTLPixelFormatR16Unorm
            width:videoWidth >> i height:videoHeight >> i mipmapped:NO];
        desc[i].storageMode = MTLStorageModeShared;
        desc[i].usage = usage;
    }
}

// The three draws of this case bind their constants as buffers. Inline bytes take a standing slab in the aperture, and
// the 35 MiB one here is sized without it: after the 24 MiB x420 import is released, a slab placed above it leaves two
// free ranges of which the larger (24 MiB) cannot hold the 26 MiB BGRA import. (pad1's aperture is 10.5 GiB.)
void drawSample(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLLibrary> shaders, id<MTLTexture> source)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:desc];
    require(target, "allocate the video sampling target");
    auto commands = [queue commandBuffer];
    encodeRender(device, commands, shaders, target, false, false, true, source, false);
    finish(commands);
}

uint64_t importAndDrawVideo(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLLibrary> shaders, IOSurfaceRef surface)
{
    const auto before = readStats();
    MTLTextureDescriptor* desc[2];
    videoDescriptors(desc);
    id<MTLTexture> views[2];
    for (unsigned i = 0; i < 2; ++i) {
        views[i] = [device newTextureWithDescriptor:desc[i] iosurface:surface plane:i];
        require(views[i], "import a real x420 plane");
    }
    const auto live = readStats();
    require(live.liveImports == before.liveImports + 1 && live.boImports == before.boImports + 1 &&
            live.liveImportBytes > before.liveImportBytes + videoAllocation &&
            live.liveImportBytes <= before.liveImportBytes + videoAllocation + 2 * page,
            "two x420 planes share one bounded whole-surface import");
    require(views[0].buffer.gpuAddress == views[1].buffer.gpuAddress, "x420 planes must share their IOVA");
    drawSample(device, queue, shaders, views[0]);
    drawSample(device, queue, shaders, views[1]);
    return views[0].buffer.gpuAddress;
}

void requireBaseline(id<MTLDevice> device, const DirectHostStats& baseline, NSUInteger cache, const char* site)
{
    const auto now = readStats();
    require(now.liveImports == baseline.liveImports && now.liveImportBytes == baseline.liveImportBytes &&
            [(id)device directIOSurfaceImportCacheCount] == cache, site);
}

void normalChurn(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLLibrary> shaders, unsigned rounds)
{
    const auto baseline = readStats();
    const auto cache = [(id)device directIOSurfaceImportCacheCount];
    uint64_t videoIOVA = 0, bgraIOVA = 0;
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    for (unsigned i = 0; i < rounds; ++i) {
        @autoreleasepool {
            auto surface = videoSurface();
            const auto iova = importAndDrawVideo(device, queue, shaders, surface);
            require(!videoIOVA || videoIOVA == iova, "released x420 imports did not return their IOVA range");
            videoIOVA = iova;
            CFRelease(surface);
        }
        requireBaseline(device, baseline, cache, "distinct x420 import/draw/release grew import residency");
        @autoreleasepool {
            const PixelSurface surface(3200, 2136, false);
            auto target = makeTarget(device, surface);
            const auto iova = target.buffer.gpuAddress;
            require(!bgraIOVA || bgraIOVA == iova, "released BGRA imports did not return their IOVA range");
            bgraIOVA = iova;
            drawImport(queue, pipeline, vertex, target);
        }
        requireBaseline(device, baseline, cache, "distinct 3200x2136 BGRA import/draw/release grew import residency");
    }
    printf("import-recovery: %u distinct x420 and BGRA surfaces stayed at baseline with reusable IOVAs\n", rounds);
}

void apertureProbe(id<MTLDevice> device)
{
    const auto baseline = readStats();
    const auto cache = [(id)device directIOSurfaceImportCacheCount];
    @autoreleasepool {
        // The 40 MiB advertised test window has a 35 MiB render aperture.
        // Hold one private page so the largest legal BO cannot be reserved.
        auto page = [device newBufferWithLength:4096 options:shared];
        require(page, "allocate the aperture diagnostic sentinel page");
        auto buffer = [device newBufferWithLength:35 * 1024 * 1024 options:shared];
        require(!buffer, "the aperture diagnostic probe unexpectedly allocated a BO");
    }
    requireBaseline(device, baseline, cache, "the refused aperture probe changed residency");
}

void thresholdProbe(id<MTLDevice> device)
{
    const auto baseline = readStats();
    const auto cache = [(id)device directIOSurfaceImportCacheCount];
    @autoreleasepool {
        MTLTextureDescriptor* desc[2];
        videoDescriptors(desc);
        id<MTLTexture> views[4];
        for (unsigned surfaceIndex = 0; surfaceIndex < 2; ++surfaceIndex) {
            auto surface = videoSurface();
            for (unsigned plane = 0; plane < 2; ++plane) {
                views[surfaceIndex * 2 + plane] = [device newTextureWithDescriptor:desc[plane] iosurface:surface plane:plane];
                require(views[surfaceIndex * 2 + plane], "import the threshold diagnostic x420 plane");
            }
            CFRelease(surface);
        }
        require(readStats().liveImports == baseline.liveImports + 2,
                "the threshold probe did not hold exactly two whole-surface imports");
    }
    requireBaseline(device, baseline, cache, "the threshold diagnostic probe retained an import");
}

void lostAndReopen(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLLibrary> shaders)
{
    const auto baseline = readStats();
    const auto cache = [(id)device directIOSurfaceImportCacheCount];
    uint64_t lostBytes = 0;
    @autoreleasepool {
        auto surface = videoSurface();
        MTLTextureDescriptor* desc[2];
        videoDescriptors(desc);
        id<MTLTexture> views[2];
        for (unsigned i = 0; i < 2; ++i) {
            views[i] = [device newTextureWithDescriptor:desc[i] iosurface:surface plane:i];
            require(views[i], "import the pre-loss x420 frame");
        }
        auto* targetDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        targetDesc.storageMode = MTLStorageModeShared;
        targetDesc.usage = MTLTextureUsageRenderTarget;
        auto target = [device newTextureWithDescriptor:targetDesc];
        auto commands = [queue commandBuffer];
        require(symbol<decltype(&dmHoldNextFence)>("dmHoldNextFence")(), "arm the one-fence loss fixture");
        encodeRender(device, commands, shaders, target, false, false, true, views[0], false);
        [commands commit];
        require(symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence")(),
                "the pre-loss frame did not reach its fence");
        require(symbol<decltype(&dmNotifyVmLoss)>("dmNotifyVmLoss")(), "inject the real VM loss gate");
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusError, "NotResponding must fail the lost frame");
        lostBytes = readStats().liveImportBytes;
        require(lostBytes > baseline.liveImportBytes, "the unresolved frame must retain its import before revival");
        CFRelease(surface);
    }
    require(readStats().liveImportBytes == lostBytes, "releasing the caller dropped the unresolved frame too early");

    // Every offered frame is refused at BoMap. Its unmapped BoImport is released
    // immediately; only the one unresolved pre-loss import may remain resident.
    for (unsigned i = 0; i < 4; ++i) {
        @autoreleasepool {
            auto surface = videoSurface();
            MTLTextureDescriptor* desc[2];
            videoDescriptors(desc);
            require(![device newTextureWithDescriptor:desc[0] iosurface:surface plane:0] &&
                    ![device newTextureWithDescriptor:desc[1] iosurface:surface plane:1],
                    "a lost device queued or accepted an x420 frame");
            CFRelease(surface);
        }
        require(readStats().liveImportBytes == lostBytes && readStats().liveImports == baseline.liveImports + 1,
                "a BoMap-refused x420 frame stayed pinned");
        @autoreleasepool {
            const PixelSurface surface(3200, 2136, false);
            auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                width:3200 height:2136 mipmapped:NO];
            desc.storageMode = MTLStorageModeShared;
            desc.usage = MTLTextureUsageShaderRead;
            require(![device newTextureWithDescriptor:desc iosurface:surface.surface plane:0],
                    "a lost device queued or accepted a BGRA frame");
        }
        require(readStats().liveImportBytes == lostBytes && readStats().liveImports == baseline.liveImports + 1,
                "a BoMap-refused BGRA frame stayed pinned");
    }

    require(symbol<decltype(&dmReviveVm)>("dmReviveVm")(), "reopen VM access after publishing the lost fence discard");
    finish([[device newCommandQueue] commandBuffer]); // resync observes the exact discard and releases the old frame.
    requireBaseline(device, baseline, cache, "the reopened device kept the lost frame's import pinned");
    normalChurn(device, queue, shaders, 1);
    puts("import-recovery: lost offers dropped, exact-discard reopen released the old import");
}

void mixedComputeFirst(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLLibrary> shaders)
{
    const auto baseline = readStats();
    const auto cache = [(id)device directIOSurfaceImportCacheCount];
    @autoreleasepool {
        auto surface = videoSurface();
        MTLTextureDescriptor* desc[2];
        videoDescriptors(desc);
        id<MTLTexture> views[2];
        for (unsigned i = 0; i < 2; ++i) {
            views[i] = [device newTextureWithDescriptor:desc[i] iosurface:surface plane:i];
            require(views[i], "import the mixed recovery x420 plane");
        }

        NSError* error = nil;
        auto source = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void recoverSample(texture2d<float> image [[texture(0)]], device uint* result [[buffer(0)]]) {"
            " constexpr sampler filter(coord::normalized, address::clamp_to_edge, filter::linear);"
            " result[0] = uint(image.sample(filter, float2(0.5)).r * 255.0); }" options:nil error:&error];
        require(source && !error, error.localizedDescription.UTF8String ?: "compile the mixed recovery sampler");
        auto pipeline = [device newComputePipelineStateWithFunction:[source newFunctionWithName:@"recoverSample"] error:&error];
        auto result = [device newBufferWithLength:16 options:shared];
        require(pipeline && result && !error, "create the mixed recovery compute pipeline");

        require(symbol<decltype(&dmHoldNextFence)>("dmHoldNextFence")(), "arm the mixed recovery loss fixture");
        auto compute = [queue commandBuffer];
        auto encoder = [compute computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setTexture:views[1] atIndex:0]; // Chroma reaches the compute fence first.
        [encoder setBuffer:result offset:0 atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
        [compute commit];
        require(symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence")(),
                "the mixed compute command did not reach its fence");

        auto* targetDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
            width:64 height:64 mipmapped:NO];
        targetDesc.storageMode = MTLStorageModeShared;
        targetDesc.usage = MTLTextureUsageRenderTarget;
        auto target = [device newTextureWithDescriptor:targetDesc];
        auto render = [[device newCommandQueue] commandBuffer];
        encodeRender(device, render, shaders, target, false, false, true, views[0], false);
        [render commit];
        require(symbol<decltype(&dmNotifyVmLoss)>("dmNotifyVmLoss")(), "lose the mixed compute-first connection");
        [compute waitUntilCompleted];
        [render waitUntilCompleted];
        require(compute.status == MTLCommandBufferStatusError && render.status == MTLCommandBufferStatusError,
                "NotResponding must fail both mixed commands before revival");
        require(readStats().liveImportBytes > baseline.liveImportBytes,
                "the mixed unresolved commands must retain their x420 import");
        CFRelease(surface);
    }
    require(readStats().liveImportBytes > baseline.liveImportBytes,
            "caller release freed the mixed import before its exact fence outcome");
    require(symbol<decltype(&dmReviveVm)>("dmReviveVm")(), "revive the mixed compute-first connection");
    finish([[device newCommandQueue] commandBuffer]); // Exact discard must release both owners before this succeeds.
    requireBaseline(device, baseline, cache, "mixed compute-first revival kept the x420 import pinned");
    require([(id)device directAbandonedResidencyCount] == 0,
            "recoverable compute NotResponding populated abandonedResidency");
    puts("import-recovery: mixed compute-first exact discard released the import and admitted new work");
}

} // namespace importRecoveryFixture

void dm81(id<MTLDevice> device, char** argv)
{
    auto queue = [device newCommandQueue];
    auto shaders = library(device, argv[2]);
    symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence")();
    const bool loss = std::string_view(argv[5]).ends_with("+loss");
    const bool mixed = std::string_view(argv[5]).ends_with("+mixed");
    if (loss || mixed)
        importRecoveryFixture::thresholdProbe(device);
    importRecoveryFixture::normalChurn(device, queue, shaders, 4);
    if (loss) {
        importRecoveryFixture::lostAndReopen(device, queue, shaders);
    } else if (mixed) {
        importRecoveryFixture::mixedComputeFirst(device, queue, shaders);
    } else {
        importRecoveryFixture::apertureProbe(device);
    }
}
