/* SPDX-License-Identifier: MIT */
// dm-30: overlapping automatic-heap command buffers across useHeap:,
// commandBuffer useResidencySet:, and queue addResidencySet: must not
// transitively pin dropped ranges past their capturing command buffers,
// must keep in-flight ranges reserved without poison/aliasing, and must
// retain every caller-owned lease kind (textures, buffers, views,
// buffer-backed textures) while preserving makeAliasable semantics.
// DM_DEFAULT_MODES: +hold

namespace dm30Fixture {

constexpr uint32_t kHeapPoison = 0xd17a11a5u;
constexpr uint32_t kFrame1Pixel = 0xff110001u;
constexpr uint32_t kFrame2Pixel = 0xff220002u;
constexpr uint32_t kFrame3Pixel = 0xff330003u;

enum class ResidencyPath {
    encoderUseHeap,
    commandBufferResidencySet,
    queueResidencySet,
};

const char* pathName(ResidencyPath path)
{
    switch (path) {
    case ResidencyPath::encoderUseHeap:
        return "useHeap";
    case ResidencyPath::commandBufferResidencySet:
        return "cbResidencySet";
    case ResidencyPath::queueResidencySet:
        return "queueResidencySet";
    }
    return "unknown";
}

MTLTextureDescriptor* textureDesc(MTLPixelFormat format, NSUInteger width, NSUInteger height,
                                  MTLStorageMode storage, MTLTextureUsage usage,
                                  BOOL gpuOptimized = YES)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                    width:width height:height mipmapped:NO];
    desc.storageMode = storage;
    desc.usage = usage;
    desc.allowGPUOptimizedContents = gpuOptimized;
    return desc;
}

id<MTLHeap> makeAutoHeap(id<MTLDevice> device, NSUInteger size, MTLStorageMode storage)
{
    auto* desc = [MTLHeapDescriptor new];
    desc.type = MTLHeapTypeAutomatic;
    desc.storageMode = storage;
    desc.size = size;
    return [device newHeapWithDescriptor:desc];
}

API_AVAILABLE(macos(15.0))
id<MTLResidencySet> makeResidencySet(id<MTLDevice> device, id<MTLHeap> heap, NSString* label)
{
    NSError* error = nil;
    auto* desc = [MTLResidencySetDescriptor new];
    desc.label = label;
    desc.initialCapacity = 2;
    id<MTLResidencySet> set = [device newResidencySetWithDescriptor:desc error:&error];
    require(set != nil, error.localizedDescription.UTF8String ?: "dm30 create residency set");
    [set addAllocation:heap];
    [set commit];
    return set;
}

uintptr_t textureGpuAddress(id<MTLTexture> texture)
{
    SEL sel = sel_registerName("virtualAddress");
    require([texture respondsToSelector:sel], "dm30 texture exposes virtualAddress");
    return uintptr_t(((void* (*)(id, SEL))objc_msgSend)(texture, sel));
}

void fillTexture(id<MTLTexture> texture, uint32_t width, uint32_t height, uint32_t pixel)
{
    std::vector<uint32_t> pixels(width * height, pixel);
    [texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0
                 withBytes:pixels.data() bytesPerRow:width * 4];
}

void checkPixels(id<MTLTexture> dst, uint32_t width, uint32_t height, uint32_t expected,
                 unsigned& badCount, unsigned& poisonCount)
{
    std::vector<uint32_t> out(width * height, 0u);
    [dst getBytes:out.data() bytesPerRow:width * 4
       fromRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0];
    for (uint32_t px : out) {
        if (px == kHeapPoison)
            ++poisonCount;
        if (px != expected)
            ++badCount;
    }
}

API_AVAILABLE(macos(15.0))
void encodePassAndResidency(id<MTLCommandBuffer> cb, ResidencyPath path, id<MTLHeap> heap,
                            id<MTLResidencySet> set, id<MTLTexture> dummyColor,
                            id<MTLBuffer> stageSrc, id<MTLTexture> blitSrc, id<MTLTexture> blitDst,
                            uint32_t width, uint32_t height)
{
    @autoreleasepool {
        if (path == ResidencyPath::commandBufferResidencySet)
            [cb useResidencySet:set];
        if (blitSrc && blitDst) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            if (stageSrc) {
                [blit copyFromBuffer:stageSrc sourceOffset:0 sourceBytesPerRow:width * 4
                   sourceBytesPerImage:width * height * 4 sourceSize:MTLSizeMake(width, height, 1)
                           toTexture:blitSrc destinationSlice:0 destinationLevel:0
                   destinationOrigin:MTLOriginMake(0, 0, 0)];
            }
            [blit copyFromTexture:blitSrc sourceSlice:0 sourceLevel:0
                     sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
                        toTexture:blitDst destinationSlice:0 destinationLevel:0
                destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            blit = nil;
        }
        // Always encode a tiny render pass on an unrelated non-heap target so:
        // (1) encoder useHeap:stages: is exercised on a real render encoder, and
        // (2) in +hold mode the command buffer hits the held GPU fence.
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = dummyColor;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        if (path == ResidencyPath::encoderUseHeap)
            [enc useHeap:heap stages:MTLRenderStageVertex | MTLRenderStageFragment];
        [enc endEncoding];
        pass.colorAttachments[0].texture = nil;
        enc = nil;
    }
}

struct API_AVAILABLE(macos(15.0)) OverlapLane {
    ResidencyPath path;
    bool indirectOnly; // true: retained CB without direct binding to T1/T2/T3; false: unretained CB + blit
    id<MTLHeap> heap;
    id<MTLCommandQueue> queue;
    id<MTLResidencySet> set;
    id<MTLTexture> dummyColor;
    id<MTLTexture> dst1;
    id<MTLTexture> dst2;
    id<MTLTexture> dst3;
    id<MTLCommandBuffer> cb1;
    id<MTLCommandBuffer> cb2;
    id<MTLCommandBuffer> cb3;
    uintptr_t t1Addr = 0;
    uintptr_t t2Addr = 0;
    uintptr_t t3Addr = 0;
};

// Runs three overlapping command buffers on a 2-slot automatic heap across
// (a) encoder useHeap:, (b) commandBuffer useResidencySet:, and
// (c) queue addResidencySet:, in both retained indirect-only mode and
// unretained blit+residency mode.
// When heldFence is true, cb1 parks on the real host held-fence gate
// (piano_phase3_host_wait_for_fence / release_fence) and retires while cb2 is
// still in flight (parked on ev2).
API_AVAILABLE(macos(15.0))
void overlapThreeFrames(id<MTLDevice> device, bool heldFence)
{
    constexpr uint32_t W = 64, H = 64;
    auto* texDesc = textureDesc(MTLPixelFormatBGRA8Unorm, W, H, MTLStorageModeShared,
                                MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, NO);
    auto* dummyDesc = textureDesc(MTLPixelFormatBGRA8Unorm, 16, 16, MTLStorageModePrivate,
                                  MTLTextureUsageRenderTarget, YES);
    const auto sa = [device heapTextureSizeAndAlignWithDescriptor:texDesc];
    require(sa.size >= W * H * 4 && sa.align == 4096, "dm30 query 64x64 heap texture size");
    const NSUInteger slotBytes = sa.size;

    @autoreleasepool {
        id<MTLSharedEvent> ev1 = heldFence ? nil : [device newSharedEvent];
        id<MTLSharedEvent> ev2 = [device newSharedEvent];
        id<MTLSharedEvent> ev3 = [device newSharedEvent];
        std::vector<uint32_t> f2Pixels(W * H, kFrame2Pixel);
        id<MTLBuffer> f2Staging = [device newBufferWithBytes:f2Pixels.data()
                                                      length:f2Pixels.size() * sizeof(uint32_t)
                                                     options:MTLResourceStorageModeShared];
        require(ev2 && ev3 && f2Staging && (heldFence || ev1), "dm30 allocate overlap shared events");

        const ResidencyPath paths[] = {
            ResidencyPath::encoderUseHeap,
            ResidencyPath::commandBufferResidencySet,
            ResidencyPath::queueResidencySet,
        };
        std::vector<OverlapLane> lanes;
        lanes.reserve(6);
        for (bool indirectOnly : {true, false}) {
            for (ResidencyPath path : paths) {
                OverlapLane lane{};
                lane.path = path;
                lane.indirectOnly = indirectOnly;
                lane.heap = makeAutoHeap(device, slotBytes * 2, MTLStorageModeShared);
                lane.queue = [device newCommandQueue];
                lane.dummyColor = [device newTextureWithDescriptor:dummyDesc];
                require(lane.heap && lane.queue && lane.dummyColor, "dm30 allocate lane fixtures");
                if (path != ResidencyPath::encoderUseHeap) {
                    lane.set = makeResidencySet(device, lane.heap,
                        [NSString stringWithFormat:@"dm30-%s-%d", pathName(path), int(indirectOnly)]);
                    if (path == ResidencyPath::queueResidencySet)
                        [lane.queue addResidencySet:lane.set];
                }
                if (!indirectOnly) {
                    lane.dst1 = [device newTextureWithDescriptor:texDesc];
                    lane.dst2 = [device newTextureWithDescriptor:texDesc];
                    lane.dst3 = [device newTextureWithDescriptor:texDesc];
                    require(lane.dst1 && lane.dst2 && lane.dst3, "dm30 allocate blit destinations");
                    fillTexture(lane.dst1, W, H, 0u);
                    fillTexture(lane.dst2, W, H, 0u);
                    fillTexture(lane.dst3, W, H, 0u);
                }
                lanes.push_back(std::move(lane));
            }
        }

        // Pre-populate every lane's Frame-1 texture BEFORE entering the held
        // fence so replaceRegion: uploads never block behind the held fence.
        std::vector<id<MTLTexture>> frame1Textures(lanes.size());
        for (size_t i = 0; i < lanes.size(); ++i) {
            auto& lane = lanes[i];
            id<MTLTexture> t1 = [lane.heap newTextureWithDescriptor:texDesc];
            require(t1 != nil && lane.heap.usedSize == slotBytes, "dm30 allocate T1 in 2-slot heap");
            lane.t1Addr = textureGpuAddress(t1);
            if (!lane.indirectOnly)
                fillTexture(t1, W, H, kFrame1Pixel);
            frame1Textures[i] = t1;
        }

        // Frame 1: commit cb1 and drop T1 immediately while cb1 is in flight.
        for (size_t i = 0; i < lanes.size(); ++i) {
            auto& lane = lanes[i];
            lane.cb1 = lane.indirectOnly ? [lane.queue commandBuffer]
                                         : [lane.queue commandBufferWithUnretainedReferences];
            if (ev1)
                [lane.cb1 encodeWaitForEvent:ev1 value:1];
            @autoreleasepool {
                encodePassAndResidency(lane.cb1, lane.path, lane.heap, lane.set, lane.dummyColor,
                                       nil, lane.indirectOnly ? nil : frame1Textures[i], lane.dst1, W, H);
                [lane.cb1 commit];
                frame1Textures[i] = nil;
            }
            if (heldFence && i == 0) {
                auto waitFence = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
                require(waitFence() && lane.cb1.status != MTLCommandBufferStatusCompleted,
                        "dm30 cb1 did not reach the held fence");
            }
            // T1's range MUST stay reserved while cb1 is still in flight.
            require(lane.cb1.status != MTLCommandBufferStatusCompleted,
                    "dm30 cb1 retired before overlap check");
            require(lane.heap.usedSize == slotBytes,
                    "dm30 dropped T1 range freed prematurely while cb1 was in flight");
        }

        // Frame 2 (while every cb1 is still in flight): allocate T2 (slot 2),
        // commit cb2 (parked on ev2), drop T2 immediately.
        for (auto& lane : lanes) {
            lane.cb2 = lane.indirectOnly ? [lane.queue commandBuffer]
                                         : [lane.queue commandBufferWithUnretainedReferences];
            [lane.cb2 encodeWaitForEvent:ev2 value:1];
            @autoreleasepool {
                id<MTLTexture> t2 = [lane.heap newTextureWithDescriptor:texDesc];
                require(t2 != nil && lane.heap.usedSize == slotBytes * 2, "dm30 allocate T2 in 2-slot heap");
                lane.t2Addr = textureGpuAddress(t2);
                require(lane.t2Addr != lane.t1Addr, "dm30 T2 aliased in-flight T1 range");
                if (!heldFence && !lane.indirectOnly)
                    fillTexture(t2, W, H, kFrame2Pixel);
                encodePassAndResidency(lane.cb2, lane.path, lane.heap, lane.set, lane.dummyColor,
                                       (heldFence && !lane.indirectOnly) ? f2Staging : nil,
                                       lane.indirectOnly ? nil : t2, lane.dst2, W, H);
                [lane.cb2 commit];
                t2 = nil;
            }
            require(lane.heap.usedSize == slotBytes * 2,
                    "dm30 2-slot heap did not keep both in-flight ranges reserved");
        }

        // Retire cb1 while every cb2 remains parked in flight on ev2.
        if (heldFence) {
            auto releaseFence = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
            releaseFence();
        } else {
            ev1.signaledValue = 1;
        }
        for (auto& lane : lanes) {
            [lane.cb1 waitUntilCompleted];
            require(lane.cb1.status == MTLCommandBufferStatusCompleted && !lane.cb1.error,
                    "dm30 cb1 failed");
            require(lane.cb2.status != MTLCommandBufferStatusCompleted,
                    "dm30 cb2 completed before ev2 signal");
        }

        // Frame 3 (while cb2 is STILL in flight):
        // T1's range MUST have returned when cb1 retired, so T3 MUST fit in slot 1,
        // while T2's range MUST remain reserved so a 3rd simultaneous allocation fails.
        std::vector<id<MTLTexture>> frame3Textures(lanes.size());
        unsigned frame3Failures = 0;
        for (size_t i = 0; i < lanes.size(); ++i) {
            auto& lane = lanes[i];
            const NSUInteger usedAfterCb1 = lane.heap.usedSize;
            id<MTLTexture> t3 = [lane.heap newTextureWithDescriptor:texDesc];
            printf("heap-overlap mode=%s path=%s style=%s used_after_cb1=%lu t3_placed=%d\n",
                   heldFence ? "hold" : "event", pathName(lane.path),
                   lane.indirectOnly ? "retained-indirect" : "unretained-blit",
                   (unsigned long)usedAfterCb1, int(t3 != nil));
            if (usedAfterCb1 != slotBytes || t3 == nil)
                ++frame3Failures;
            frame3Textures[i] = t3;
        }
        require(frame3Failures == 0,
                "dm30 frame-3 allocation failed: dropped T1 lease stayed chain-pinned by in-flight cb2");
        for (size_t i = 0; i < lanes.size(); ++i) {
            auto& lane = lanes[i];
            lane.cb3 = lane.indirectOnly ? [lane.queue commandBuffer]
                                         : [lane.queue commandBufferWithUnretainedReferences];
            [lane.cb3 encodeWaitForEvent:ev3 value:1];
            @autoreleasepool {
                id<MTLTexture> t3 = frame3Textures[i];
                frame3Textures[i] = nil;
                lane.t3Addr = textureGpuAddress(t3);
                require(lane.t3Addr == lane.t1Addr && lane.t3Addr != lane.t2Addr,
                        "dm30 T3 must reuse retired T1 slot without aliasing in-flight T2");
                id<MTLTexture> overflow = [lane.heap newTextureWithDescriptor:texDesc];
                require(overflow == nil,
                        "dm30 in-flight T2 range was handed out while cb2 was still in flight");
                if (!lane.indirectOnly)
                    fillTexture(t3, W, H, kFrame3Pixel);
                encodePassAndResidency(lane.cb3, lane.path, lane.heap, lane.set, lane.dummyColor,
                                       nil, lane.indirectOnly ? nil : t3, lane.dst3, W, H);
                [lane.cb3 commit];
                t3 = nil;
            }
        }

        // Retire cb2 while cb3 remains parked on ev3, verifying cb3 did not chain-pin T2 either.
        ev2.signaledValue = 1;
        std::vector<id<MTLTexture>> kept;
        kept.reserve(lanes.size());
        for (auto& lane : lanes) {
            [lane.cb2 waitUntilCompleted];
            require(lane.cb2.status == MTLCommandBufferStatusCompleted && !lane.cb2.error,
                    "dm30 cb2 failed");
            require(lane.cb3.status != MTLCommandBufferStatusCompleted,
                    "dm30 cb3 completed before ev3 signal");
            const NSUInteger usedAfterCb2 = lane.heap.usedSize;
            id<MTLTexture> t4 = [lane.heap newTextureWithDescriptor:texDesc];
            require(usedAfterCb2 == slotBytes && t4 != nil,
                    "dm30 frame-4 allocation failed: dropped T2 lease stayed chain-pinned by in-flight cb3");
            const uintptr_t t4Addr = textureGpuAddress(t4);
            require(t4Addr == lane.t2Addr && t4Addr != lane.t3Addr,
                    "dm30 T4 must reuse retired T2 slot without aliasing in-flight T3");
            // Keep T4 caller-owned through cb3 completion to verify usedSize drains
            // to the exact caller-owned total before draining to 0 after T4 = nil.
            kept.push_back(t4);
        }

        ev3.signaledValue = 1;
        unsigned totalBad = 0, totalPoison = 0;
        for (size_t i = 0; i < lanes.size(); ++i) {
            auto& lane = lanes[i];
            [lane.cb3 waitUntilCompleted];
            require(lane.cb3.status == MTLCommandBufferStatusCompleted && !lane.cb3.error,
                    "dm30 cb3 failed");
            if (!lane.indirectOnly) {
                checkPixels(lane.dst1, W, H, kFrame1Pixel, totalBad, totalPoison);
                checkPixels(lane.dst2, W, H, kFrame2Pixel, totalBad, totalPoison);
                checkPixels(lane.dst3, W, H, kFrame3Pixel, totalBad, totalPoison);
            }
            require(lane.heap.usedSize == slotBytes,
                    "dm30 idle heap usedSize did not match caller-owned T4 total");
            kept[i] = nil;
            require(lane.heap.usedSize == 0,
                    "dm30 idle heap usedSize did not drain to zero after dropping caller-owned texture");
            if (const char* setting = std::getenv("PIANO_DIRECT_HEAP_POISON_ON_FREE");
                setting && std::strcmp(setting, "1") == 0) {
                @autoreleasepool {
                    id<MTLBuffer> probe = [lane.heap newBufferWithLength:4096 options:MTLResourceStorageModeShared];
                    require(probe != nil && probe.contents != nullptr, "dm30 allocate retired poison probe");
                    const uint32_t word = *static_cast<const uint32_t*>(probe.contents);
                    require(word == kHeapPoison, "dm30 poison-on-free did not arm retired heap bytes");
                    probe = nil;
                }
                require(lane.heap.usedSize == 0, "dm30 heap usedSize nonzero after poison probe drop");
            }
            if (lane.path == ResidencyPath::queueResidencySet && lane.set)
                [lane.queue removeResidencySet:lane.set];
        }
        printf("heap-overlap-summary mode=%s lanes=%zu bad_pixels=%u poison_pixels=%u\n",
               heldFence ? "hold" : "event", lanes.size(), totalBad, totalPoison);
        require(totalBad == 0 && totalPoison == 0,
                "dm30 overlapping heap frames observed aliasing or poison pixels");
    }
}

// Exact 2-slot WindowServer 3200x2136 BGRA8Unorm Private automatic heap
// (2 * 27,340,800 = 54,681,600 B) across (a) useHeap:, (b) cb useResidencySet:,
// and (c) queue addResidencySet:.
API_AVAILABLE(macos(15.0))
void overlapFullscreen3200x2136(id<MTLDevice> device)
{
    auto* loginDesc = textureDesc(MTLPixelFormatBGRA8Unorm, 3200, 2136, MTLStorageModePrivate,
                                  MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, YES);
    auto* dummyDesc = textureDesc(MTLPixelFormatBGRA8Unorm, 16, 16, MTLStorageModePrivate,
                                  MTLTextureUsageRenderTarget, YES);
    const auto query = [device heapTextureSizeAndAlignWithDescriptor:loginDesc];
    require(query.size == 27340800 && query.align == 4096, "dm30 3200x2136 heap texture size");
    const NSUInteger slotBytes = query.size;

    for (ResidencyPath path : {ResidencyPath::encoderUseHeap,
                               ResidencyPath::commandBufferResidencySet,
                               ResidencyPath::queueResidencySet}) {
        @autoreleasepool {
            id<MTLHeap> heap = makeAutoHeap(device, slotBytes * 2, MTLStorageModePrivate);
            id<MTLCommandQueue> queue = [device newCommandQueue];
            id<MTLTexture> dummy = [device newTextureWithDescriptor:dummyDesc];
            id<MTLSharedEvent> ev1 = [device newSharedEvent];
            id<MTLSharedEvent> ev2 = [device newSharedEvent];
            require(heap && queue && dummy && ev1 && ev2, "dm30 allocate 3200x2136 2-slot fixtures");
            id<MTLResidencySet> set = nil;
            if (path != ResidencyPath::encoderUseHeap) {
                set = makeResidencySet(device, heap, [NSString stringWithFormat:@"dm30-fs-%s", pathName(path)]);
                if (path == ResidencyPath::queueResidencySet) {
                    if (@available(macOS 15.0, *))
                        [queue addResidencySet:set];
                }
            }

            id<MTLCommandBuffer> cb1 = [queue commandBuffer];
            [cb1 encodeWaitForEvent:ev1 value:1];
            @autoreleasepool {
                id<MTLTexture> t1 = [heap newTextureWithDescriptor:loginDesc];
                require(t1 != nil && heap.usedSize == slotBytes, "dm30 place 3200x2136 T1");
                encodePassAndResidency(cb1, path, heap, set, dummy, nil, nil, nil, 0, 0);
                [cb1 commit];
                t1 = nil;
            }
            require(heap.usedSize == slotBytes, "dm30 3200x2136 T1 must stay pinned by cb1");

            id<MTLCommandBuffer> cb2 = [queue commandBuffer];
            [cb2 encodeWaitForEvent:ev2 value:1];
            @autoreleasepool {
                id<MTLTexture> t2 = [heap newTextureWithDescriptor:loginDesc];
                require(t2 != nil && heap.usedSize == slotBytes * 2, "dm30 place 3200x2136 T2");
                encodePassAndResidency(cb2, path, heap, set, dummy, nil, nil, nil, 0, 0);
                [cb2 commit];
                t2 = nil;
            }

            ev1.signaledValue = 1;
            [cb1 waitUntilCompleted];
            require(cb1.status == MTLCommandBufferStatusCompleted && !cb1.error, "dm30 3200x2136 cb1 failed");
            require(cb2.status != MTLCommandBufferStatusCompleted, "dm30 3200x2136 cb2 retired early");

            id<MTLCommandBuffer> cb3 = [queue commandBuffer];
            @autoreleasepool {
                const NSUInteger usedAfterCb1 = heap.usedSize;
                id<MTLTexture> t3 = [heap newTextureWithDescriptor:loginDesc];
                printf("heap-overlap-3200x2136 path=%s used_after_cb1=%lu t3_placed=%d\n",
                       pathName(path), (unsigned long)usedAfterCb1, int(t3 != nil));
                require(usedAfterCb1 == slotBytes && t3 != nil,
                        "dm30 3200x2136 frame-3 allocation failed: T1 stayed chain-pinned by cb2");
                id<MTLTexture> overflow = [heap newTextureWithDescriptor:loginDesc];
                require(overflow == nil, "dm30 3200x2136 in-flight T2 range handed out");
                encodePassAndResidency(cb3, path, heap, set, dummy, nil, nil, nil, 0, 0);
                [cb3 commit];
                t3 = nil;
            }

            ev2.signaledValue = 1;
            [cb2 waitUntilCompleted];
            [cb3 waitUntilCompleted];
            require(cb2.status == MTLCommandBufferStatusCompleted && !cb2.error &&
                    cb3.status == MTLCommandBufferStatusCompleted && !cb3.error,
                    "dm30 3200x2136 cb2/cb3 failed");
            require(heap.usedSize == 0, "dm30 3200x2136 heap did not drain to zero");
            if (path == ResidencyPath::queueResidencySet && set) {
                if (@available(macOS 15.0, *))
                    [queue removeResidencySet:set];
            }
        }
    }
}

// Verify every automatic-heap lease kind:
// (1) heap buffer (dropped -> not chain-pinned, in-flight -> not poisoned),
// (2) texture view whose root was dropped (caller owns view -> root still alive -> lease MUST be captured),
// (3) buffer-backed texture whose heap buffer was dropped (caller owns texture -> buffer still alive -> lease MUST be captured),
// (4) makeAliasable (unchanged immediate reuse even while in flight).
API_AVAILABLE(macos(15.0))
void leaseKindsCallerOwned(id<MTLDevice> device)
{
    auto* dummyDesc = textureDesc(MTLPixelFormatBGRA8Unorm, 16, 16, MTLStorageModePrivate,
                                  MTLTextureUsageRenderTarget, YES);

    // 1. Heap buffer overlapping 3 CBs with useHeap:
    @autoreleasepool {
        const auto sa = [device heapBufferSizeAndAlignWithLength:4096 options:MTLResourceStorageModeShared];
        require(sa.size >= 4096, "dm30 query 4096-byte heap buffer");
        id<MTLHeap> heap = makeAutoHeap(device, sa.size * 2, MTLStorageModeShared);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLTexture> dummy = [device newTextureWithDescriptor:dummyDesc];
        id<MTLSharedEvent> ev1 = [device newSharedEvent];
        id<MTLSharedEvent> ev2 = [device newSharedEvent];
        require(heap && queue && dummy && ev1 && ev2, "dm30 allocate buffer-overlap fixtures");

        uint64_t b1Addr = 0, b2Addr = 0;
        const uint32_t* b2Ptr = nullptr;
        id<MTLCommandBuffer> cb1 = [queue commandBuffer];
        [cb1 encodeWaitForEvent:ev1 value:1];
        @autoreleasepool {
            id<MTLBuffer> b1 = [heap newBufferWithLength:4096 options:MTLResourceStorageModeShared];
            require(b1 != nil && b1.contents != nullptr, "dm30 allocate heap buffer B1");
            b1Addr = b1.gpuAddress;
            *static_cast<uint32_t*>(b1.contents) = kFrame1Pixel;
            encodePassAndResidency(cb1, ResidencyPath::encoderUseHeap, heap, nil, dummy, nil, nil, nil, 0, 0);
            [cb1 commit];
            b1 = nil;
        }
        require(heap.usedSize == sa.size, "dm30 dropped B1 must remain pinned by cb1");

        id<MTLCommandBuffer> cb2 = [queue commandBuffer];
        [cb2 encodeWaitForEvent:ev2 value:1];
        @autoreleasepool {
            id<MTLBuffer> b2 = [heap newBufferWithLength:4096 options:MTLResourceStorageModeShared];
            require(b2 != nil && b2.contents != nullptr, "dm30 allocate heap buffer B2");
            b2Addr = b2.gpuAddress;
            require(b2Addr != b1Addr, "dm30 B2 aliased in-flight B1");
            b2Ptr = static_cast<const uint32_t*>(b2.contents);
            *static_cast<uint32_t*>(b2.contents) = kFrame2Pixel;
            encodePassAndResidency(cb2, ResidencyPath::encoderUseHeap, heap, nil, dummy, nil, nil, nil, 0, 0);
            [cb2 commit];
            b2 = nil;
        }

        ev1.signaledValue = 1;
        [cb1 waitUntilCompleted];
        require(cb1.status == MTLCommandBufferStatusCompleted && !cb1.error, "dm30 buffer cb1 failed");
        require(heap.usedSize == sa.size, "dm30 buffer B1 stayed chain-pinned by cb2");
        @autoreleasepool {
            id<MTLBuffer> b3 = [heap newBufferWithLength:4096 options:MTLResourceStorageModeShared];
            require(b3 != nil && b3.gpuAddress == b1Addr && b3.gpuAddress != b2Addr,
                    "dm30 buffer B3 failed to reuse retired B1 slot");
            *static_cast<uint32_t*>(b3.contents) = kFrame3Pixel;
            require(*b2Ptr == kFrame2Pixel, "dm30 in-flight B2 contents poisoned or aliased");
            b3 = nil;
        }
        ev2.signaledValue = 1;
        [cb2 waitUntilCompleted];
        require(cb2.status == MTLCommandBufferStatusCompleted && !cb2.error, "dm30 buffer cb2 failed");
        require(heap.usedSize == 0, "dm30 buffer heap did not drain to zero");
    }

    // 2. Texture view whose root was dropped before useHeap: (caller still owns view).
    @autoreleasepool {
        auto* texDesc = textureDesc(MTLPixelFormatBGRA8Unorm, 32, 32, MTLStorageModeShared,
                                    MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, NO);
        const auto sa = [device heapTextureSizeAndAlignWithDescriptor:texDesc];
        id<MTLHeap> heap = makeAutoHeap(device, sa.size * 2, MTLStorageModeShared);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLTexture> dummy = [device newTextureWithDescriptor:dummyDesc];
        id<MTLSharedEvent> ev1 = [device newSharedEvent];
        id<MTLSharedEvent> ev2 = [device newSharedEvent];
        require(heap && queue && dummy && ev1 && ev2, "dm30 allocate view-lease fixtures");

        id<MTLTexture> view = nil;
        @autoreleasepool {
            id<MTLTexture> root = [heap newTextureWithDescriptor:texDesc];
            require(root != nil, "dm30 allocate view root texture");
            view = [root newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
            require(view != nil, "dm30 create heap texture view");
            root = nil; // Caller drops root, keeps view.
        }
        id<MTLCommandBuffer> cb1 = [queue commandBuffer];
        [cb1 encodeWaitForEvent:ev1 value:1];
        encodePassAndResidency(cb1, ResidencyPath::encoderUseHeap, heap, nil, dummy, nil, nil, nil, 0, 0);
        [cb1 commit];
        view = nil; // Now caller drops view while cb1 is in flight.
        require(heap.usedSize == sa.size, "dm30 useHeap skipped lease owned via texture view");

        id<MTLCommandBuffer> cb2 = [queue commandBuffer];
        [cb2 encodeWaitForEvent:ev2 value:1];
        encodePassAndResidency(cb2, ResidencyPath::encoderUseHeap, heap, nil, dummy, nil, nil, nil, 0, 0);
        [cb2 commit];

        ev1.signaledValue = 1;
        [cb1 waitUntilCompleted];
        require(cb1.status == MTLCommandBufferStatusCompleted && !cb1.error, "dm30 view cb1 failed");
        require(heap.usedSize == 0, "dm30 dropped view lease stayed chain-pinned by cb2");

        ev2.signaledValue = 1;
        [cb2 waitUntilCompleted];
        require(cb2.status == MTLCommandBufferStatusCompleted && !cb2.error, "dm30 view cb2 failed");
        require(heap.usedSize == 0, "dm30 view heap nonzero after idle");
    }

    // 3. Buffer-backed texture whose heap buffer was dropped before useHeap: (caller still owns texture).
    @autoreleasepool {
        auto* texDesc = textureDesc(MTLPixelFormatBGRA8Unorm, 32, 32, MTLStorageModeShared,
                                    MTLTextureUsageShaderRead, NO);
        const NSUInteger pitch = 256; // >= 32 * 4, aligned for Direct linear buffer textures
        const NSUInteger bytes = pitch * 32;
        const auto sa = [device heapBufferSizeAndAlignWithLength:bytes options:MTLResourceStorageModeShared];
        id<MTLHeap> heap = makeAutoHeap(device, sa.size * 2, MTLStorageModeShared);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLTexture> dummy = [device newTextureWithDescriptor:dummyDesc];
        id<MTLSharedEvent> ev1 = [device newSharedEvent];
        id<MTLSharedEvent> ev2 = [device newSharedEvent];
        require(heap && queue && dummy && ev1 && ev2, "dm30 allocate buffer-texture fixtures");

        id<MTLTexture> bufTex = nil;
        @autoreleasepool {
            id<MTLBuffer> buf = [heap newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            require(buf != nil, "dm30 allocate backing heap buffer");
            bufTex = [buf newTextureWithDescriptor:texDesc offset:0 bytesPerRow:pitch];
            require(bufTex != nil, "dm30 create buffer-backed heap texture");
            buf = nil; // Caller drops buffer, keeps buffer-backed texture.
        }
        id<MTLCommandBuffer> cb1 = [queue commandBuffer];
        [cb1 encodeWaitForEvent:ev1 value:1];
        encodePassAndResidency(cb1, ResidencyPath::encoderUseHeap, heap, nil, dummy, nil, nil, nil, 0, 0);
        [cb1 commit];
        bufTex = nil;
        require(heap.usedSize == sa.size, "dm30 useHeap skipped lease owned via buffer-backed texture");

        id<MTLCommandBuffer> cb2 = [queue commandBuffer];
        [cb2 encodeWaitForEvent:ev2 value:1];
        encodePassAndResidency(cb2, ResidencyPath::encoderUseHeap, heap, nil, dummy, nil, nil, nil, 0, 0);
        [cb2 commit];

        ev1.signaledValue = 1;
        [cb1 waitUntilCompleted];
        require(cb1.status == MTLCommandBufferStatusCompleted && !cb1.error, "dm30 bufTex cb1 failed");
        require(heap.usedSize == 0, "dm30 dropped buffer-texture lease stayed chain-pinned by cb2");

        ev2.signaledValue = 1;
        [cb2 waitUntilCompleted];
        require(cb2.status == MTLCommandBufferStatusCompleted && !cb2.error, "dm30 bufTex cb2 failed");
        require(heap.usedSize == 0, "dm30 buffer-texture heap nonzero after idle");
    }

    // 4. makeAliasable remains immediate even while a useHeap: CB is in flight,
    // and caller-owned non-aliasable allocations stay accounted in usedSize.
    @autoreleasepool {
        auto* texDesc = textureDesc(MTLPixelFormatBGRA8Unorm, 32, 32, MTLStorageModeShared,
                                    MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, NO);
        const auto sa = [device heapTextureSizeAndAlignWithDescriptor:texDesc];
        id<MTLHeap> heap = makeAutoHeap(device, sa.size * 2, MTLStorageModeShared);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLTexture> dummy = [device newTextureWithDescriptor:dummyDesc];
        id<MTLSharedEvent> ev = [device newSharedEvent];
        require(heap && queue && dummy && ev, "dm30 allocate makeAliasable fixtures");

        id<MTLTexture> owned = [heap newTextureWithDescriptor:texDesc];
        id<MTLTexture> aliasable = [heap newTextureWithDescriptor:texDesc];
        require(owned && aliasable && heap.usedSize == sa.size * 2, "dm30 allocate owned + aliasable");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb encodeWaitForEvent:ev value:1];
        encodePassAndResidency(cb, ResidencyPath::encoderUseHeap, heap, nil, dummy, nil, nil, nil, 0, 0);
        [cb commit];

        [aliasable makeAliasable];
        require(aliasable.isAliasable && heap.usedSize == sa.size,
                "dm30 makeAliasable did not immediately release automatic heap range");
        id<MTLTexture> reused = [heap newTextureWithDescriptor:texDesc];
        require(reused != nil && heap.usedSize == sa.size * 2,
                "dm30 range freed by makeAliasable was not immediately reusable");
        reused = nil;
        aliasable = nil;

        ev.signaledValue = 1;
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "dm30 makeAliasable cb failed");
        require(heap.usedSize == sa.size, "dm30 idle heap usedSize did not match remaining caller-owned texture");
        owned = nil;
        require(heap.usedSize == 0, "dm30 heap usedSize nonzero after releasing owned texture");
    }

    puts("Heap overlap lease-kind checks (buffer, view, buffer-texture, makeAliasable) passed");
}

} // namespace dm30Fixture

static void dm30(id<MTLDevice> device, char** argv)
{
    using namespace dm30Fixture;
    if (@available(macOS 15.0, *)) {
        const bool held = std::string_view(argv[5]).ends_with("+hold");
        overlapThreeFrames(device, held);
        if (!held) {
            overlapFullscreen3200x2136(device);
            leaseKindsCallerOwned(device);
        }
        puts("Heap overlapping useHeap and residency-set non-chaining cases passed");
        return;
    }
    require(false, "dm30 requires macOS 15+ MTLResidencySet");
}
