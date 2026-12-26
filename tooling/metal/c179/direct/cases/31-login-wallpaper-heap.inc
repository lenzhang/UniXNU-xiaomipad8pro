/* SPDX-License-Identifier: MIT */
// dm-31: WindowServer login-wallpaper 28,311,552-byte automatic heap reproducer
// (ported from claude/01-rca-display-login-wallpaper-1217 commit c32091041 into
// free case slot 31, since case 30 is 30-heap-overlap-residency.inc) plus
// host proof that heap=1 runtime tracing emits newHeap/placement/lifecycle
// events and refusal blocks naming T1/B1 and their exact holders.

namespace dm31Fixture {

constexpr NSUInteger kHeapSize = 28311552;          // 27 MiB = align_up(3200*2136*4, 1 MiB)
constexpr NSUInteger kFullWidth = 3200;
constexpr NSUInteger kFullHeight = 2136;
constexpr NSUInteger kExpectedTexSize = 27340800;   // 3200 * 2136 * 4
constexpr NSUInteger kExpectedAlign = 4096;
constexpr NSUInteger kOffset0Free = kHeapSize - kExpectedTexSize; // 970,752 B (pad2 RC1 / pad1 lock)
constexpr NSUInteger kPrefixHole = 245760;          // 0x3c000 (60 pages)
constexpr NSUInteger kPad1BootFree = kOffset0Free - kPrefixHole;  // 724,992 B (pad1 boot x2)

struct ObservedHolders {
    uintptr_t pad1BootT1 = 0;
    uintptr_t inFlightT1 = 0;
    uintptr_t computeT1 = 0;
    uintptr_t renderUseResT1 = 0;
    uintptr_t renderB1 = 0;
};

MTLTextureDescriptor* bgraPrivateDesc(NSUInteger width, NSUInteger height)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    return desc;
}

id<MTLHeap> makeAutomaticPrivateHeap(id<MTLDevice> device, NSUInteger size)
{
    auto* desc = [MTLHeapDescriptor new];
    desc.type = MTLHeapTypeAutomatic;
    desc.storageMode = MTLStorageModePrivate;
    desc.size = size;
    return [device newHeapWithDescriptor:desc];
}

uintptr_t textureGpuAddress(id<MTLTexture> texture)
{
    SEL sel = sel_registerName("virtualAddress");
    require([texture respondsToSelector:sel], "dm31 texture exposes virtualAddress");
    return uintptr_t(((void* (*)(id, SEL))objc_msgSend)(texture, sel));
}

// Reproduces the exact pad1 boot refusal signature observed on two independent
// boots (18:33:58.023 and 18:49:55.830):
//   heap_size=28311552 heap_used=27340800 heap_ranges=1
//   heap_largest_free=724992 heap_align=4096 heap_released_ranges=0
void pad1BootPrefixLayout(id<MTLDevice> device, ObservedHolders& observed)
{
    auto* fullDesc = bgraPrivateDesc(kFullWidth, kFullHeight);
    const auto sa = [device heapTextureSizeAndAlignWithDescriptor:fullDesc];
    require(sa.size == kExpectedTexSize && sa.align == kExpectedAlign,
            "dm31 3200x2136 BGRA8 private query size/align");

    // 256x240 BGRA8 linear = 245,760 B exact (pitch 1024 = 4 * 256, 60 pages).
    auto* prefixDesc = bgraPrivateDesc(256, 240);
    const auto prefixSA = [device heapTextureSizeAndAlignWithDescriptor:prefixDesc];
    require(prefixSA.size == kPrefixHole && prefixSA.align == kExpectedAlign,
            "dm31 245,760-byte prefix texture size/align");

    @autoreleasepool {
        id<MTLHeap> heap = makeAutomaticPrivateHeap(device, kHeapSize);
        require(heap != nil && heap.size == kHeapSize, "dm31 allocate 28,311,552-byte heap");

        id<MTLTexture> prefix = [heap newTextureWithDescriptor:prefixDesc];
        require(prefix != nil && heap.usedSize == kPrefixHole, "dm31 place prefix at offset 0");
        const uintptr_t prefixAddr = textureGpuAddress(prefix);

        id<MTLTexture> t1 = [heap newTextureWithDescriptor:fullDesc];
        require(t1 != nil && heap.usedSize == kPrefixHole + kExpectedTexSize,
                "dm31 place T1 above 245,760-byte prefix");
        observed.pad1BootT1 = uintptr_t((__bridge const void*)t1);
        const uintptr_t t1Addr = textureGpuAddress(t1);
        require(t1Addr - prefixAddr == kPrefixHole, "dm31 T1 placed immediately at offset 0x3c000");

        prefix = nil;
        const NSUInteger usedLive = heap.usedSize;
        const NSUInteger freeLive = [heap maxAvailableSizeWithAlignment:kExpectedAlign];
        require(usedLive == kExpectedTexSize && freeLive == kPad1BootFree,
                "dm31 freed prefix leaves 27,340,800 used and 724,992 largest free");

        // Second simultaneous 3200x2136 texture cannot fit in a 27 MiB heap
        // (Apple Metal also returns nil here).
        id<MTLTexture> t2WhileLive = [heap newTextureWithDescriptor:fullDesc];
        require(t2WhileLive == nil, "dm31 second live 3200x2136 placement must refuse");

        // CoreAnimation device fallback succeeds while heap T1 remains live.
        id<MTLTexture> fallback = [device newTextureWithDescriptor:fullDesc];
        require(fallback != nil, "dm31 standalone device.newTexture fallback succeeds");
        fallback = nil;

        // makeAliasable on T1 coalesces both surrounding free holes ([0, 245760)
        // and [27586560, 28311552)) back to the full 28,311,552 B immediately.
        [t1 makeAliasable];
        const NSUInteger usedAfterAlias = heap.usedSize;
        const NSUInteger freeAfterAlias = [heap maxAvailableSizeWithAlignment:kExpectedAlign];
        require(usedAfterAlias == 0 && freeAfterAlias == kHeapSize,
                "dm31 makeAliasable coalesces surrounding free holes");

        id<MTLTexture> t2AfterAlias = [heap newTextureWithDescriptor:fullDesc];
        require(t2AfterAlias != nil && heap.usedSize == kExpectedTexSize &&
                [heap maxAvailableSizeWithAlignment:kExpectedAlign] == kOffset0Free,
                "dm31 second 3200x2136 placement succeeds at offset 0 after makeAliasable");
        const uintptr_t t2Addr = textureGpuAddress(t2AfterAlias);
        require(t2Addr == prefixAddr, "dm31 post-alias T2 reuses offset 0");

        printf("login-wallpaper-pad1-boot heap=%lu used=%lu largest_free=%lu live_t2=%d alias_free=%lu alias_t2=%d\n",
               (unsigned long)heap.size, (unsigned long)usedLive, (unsigned long)freeLive,
               t2WhileLive != nil, (unsigned long)freeAfterAlias, t2AfterAlias != nil);
    }
}

// Reproduces the exact pad2 RC1 (18:30:57.735) and pad1 lock-screen
// (18:39:06.824) refusal signature (offset 0 -> heap_largest_free=970752)
// under a retained command buffer in flight, matching Apple Metal semantics.
void pad2AndLockOffset0Layout(id<MTLDevice> device, ObservedHolders& observed)
{
    auto* fullDesc = bgraPrivateDesc(kFullWidth, kFullHeight);
    @autoreleasepool {
        id<MTLHeap> heap = makeAutomaticPrivateHeap(device, kHeapSize);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        require(heap != nil && queue != nil, "dm31 allocate offset-0 heap and queue");

        // (a) Retained CB in flight, T1 released without makeAliasable:
        // must refuse (matching Apple M5 Pro) until waitUntilCompleted.
        id<MTLSharedEvent> ev1 = [device newSharedEvent];
        id<MTLCommandBuffer> cb1 = [queue commandBuffer];
        [cb1 encodeWaitForEvent:ev1 value:1];
        id<MTLTexture> t1 = [heap newTextureWithDescriptor:fullDesc];
        require(t1 != nil && heap.usedSize == kExpectedTexSize &&
                [heap maxAvailableSizeWithAlignment:kExpectedAlign] == kOffset0Free,
                "dm31 place offset-0 T1");
        observed.inFlightT1 = uintptr_t((__bridge const void*)t1);
        @autoreleasepool {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = t1;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto enc = [cb1 renderCommandEncoderWithDescriptor:pass];
            [enc endEncoding];
            [cb1 commit];
            pass.colorAttachments[0].texture = nil;
            enc = nil;
        }
        t1 = nil;
        const NSUInteger usedInFlight = heap.usedSize;
        const NSUInteger freeInFlight = [heap maxAvailableSizeWithAlignment:kExpectedAlign];
        id<MTLTexture> t2InFlight = [heap newTextureWithDescriptor:fullDesc];
        require(usedInFlight == kExpectedTexSize && freeInFlight == kOffset0Free && t2InFlight == nil,
                "dm31 retained CB in flight pins T1 with 970,752 free (matches Apple Metal)");

        ev1.signaledValue = 1;
        [cb1 waitUntilCompleted];
        require(cb1.status == MTLCommandBufferStatusCompleted && !cb1.error && heap.usedSize == 0,
                "dm31 retained CB completion frees offset-0 T1");

        // (b) Retained CB in flight, [T1 makeAliasable]: must succeed immediately.
        id<MTLSharedEvent> ev2 = [device newSharedEvent];
        id<MTLCommandBuffer> cb2 = [queue commandBuffer];
        [cb2 encodeWaitForEvent:ev2 value:1];
        id<MTLTexture> t1Alias = [heap newTextureWithDescriptor:fullDesc];
        require(t1Alias != nil, "dm31 place offset-0 T1 for makeAliasable");
        @autoreleasepool {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = t1Alias;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto enc = [cb2 renderCommandEncoderWithDescriptor:pass];
            [enc endEncoding];
            [cb2 commit];
            pass.colorAttachments[0].texture = nil;
            enc = nil;
        }
        [t1Alias makeAliasable];
        id<MTLTexture> t2AliasInFlight = [heap newTextureWithDescriptor:fullDesc];
        require(t2AliasInFlight != nil && heap.usedSize == kExpectedTexSize,
                "dm31 makeAliasable allows immediate T2 while retained CB is in flight");
        t2AliasInFlight = nil;
        t1Alias = nil;
        ev2.signaledValue = 1;
        [cb2 waitUntilCompleted];
        require(cb2.status == MTLCommandBufferStatusCompleted && !cb2.error && heap.usedSize == 0,
                "dm31 makeAliasable CB completes cleanly");

        printf("login-wallpaper-offset0 used_in_flight=%lu free_in_flight=%lu in_flight_t2=%d alias_in_flight_t2=1 final_used=%lu\n",
               (unsigned long)usedInFlight, (unsigned long)freeInFlight, t2InFlight != nil,
               (unsigned long)heap.usedSize);
    }
}

// Reproduces WindowServer CoreAnimation's handle=695 single-frame pattern from
// pad1-sidebar-1902/trace-sidebar.out: same-frame makeAliasable reuse
// (378x872 -> 54x54) and two simultaneous 1806x186 passes fitting while two
// simultaneous 3200x2136 passes exceed the 27 MiB heap.
void sameFrameCoreAnimationPool(id<MTLDevice> device)
{
    @autoreleasepool {
        id<MTLHeap> heap = makeAutomaticPrivateHeap(device, kHeapSize);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        require(heap != nil && queue != nil && cb != nil, "dm31 allocate CA pool fixtures");

        auto encodeClear = ^(id<MTLTexture> target) {
            @autoreleasepool {
                auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = target;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                auto enc = [cb renderCommandEncoderWithDescriptor:pass];
                [enc endEncoding];
                pass.colorAttachments[0].texture = nil;
                enc = nil;
            }
        };

        // P214 (378x872) -> makeAliasable -> P236 (54x54) in the same uncommitted CB.
        id<MTLTexture> p214 = [heap newTextureWithDescriptor:bgraPrivateDesc(378, 872)];
        require(p214 != nil, "dm31 place 378x872 CA pass texture");
        const uintptr_t p214Addr = textureGpuAddress(p214);
        encodeClear(p214);
        [p214 makeAliasable];
        id<MTLTexture> p236 = [heap newTextureWithDescriptor:bgraPrivateDesc(54, 54)];
        require(p236 != nil, "dm31 place 54x54 CA pass texture");
        const uintptr_t p236Addr = textureGpuAddress(p236);
        require(p236Addr == p214Addr, "dm31 54x54 reuses 378x872 offset in the same frame");
        encodeClear(p236);
        [p236 makeAliasable];
        p214 = nil;
        p236 = nil;

        // P9 + P10: two simultaneous 1806x186 textures fit in 27 MiB.
        auto* pairDesc = bgraPrivateDesc(1806, 186);
        id<MTLTexture> p9 = [heap newTextureWithDescriptor:pairDesc];
        id<MTLTexture> p10 = [heap newTextureWithDescriptor:pairDesc];
        require(p9 != nil && p10 != nil && textureGpuAddress(p9) != textureGpuAddress(p10),
                "dm31 two simultaneous 1806x186 CA textures fit in 27 MiB heap");
        encodeClear(p9);
        encodeClear(p10);
        [p9 makeAliasable];
        [p10 makeAliasable];
        p9 = nil;
        p10 = nil;

        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusCompleted && !cb.error && heap.usedSize == 0,
                "dm31 CA same-frame pool CB completes cleanly");

        printf("login-wallpaper-ca-pool same_frame_reuse=%d pair_1806x186_fit=1 final_used=%lu\n",
               int(p236Addr == p214Addr), (unsigned long)heap.usedSize);
    }
}

// Probes post-endEncoding retention inside a single active outer
// @autoreleasepool (no inner pool around encoder creation, matching one
// run-loop tick).
void encoderPostEndEncodingRetention(id<MTLDevice> device, ObservedHolders& observed)
{
    auto* fullDesc = bgraPrivateDesc(kFullWidth, kFullHeight);
    auto* tinyDesc = bgraPrivateDesc(16, 16);
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLTexture> dummyColor = [device newTextureWithDescriptor:tinyDesc];
    require(queue != nil && dummyColor != nil, "dm31 allocate encoder probe queue and dummy RT");

    id<MTLHeap> renderTexHeap = makeAutomaticPrivateHeap(device, kHeapSize);
    id<MTLHeap> computeTexHeap = makeAutomaticPrivateHeap(device, kHeapSize);
    id<MTLHeap> renderUseResHeap = makeAutomaticPrivateHeap(device, kHeapSize);
    id<MTLHeap> renderBufHeap = makeAutomaticPrivateHeap(device, kHeapSize);
    require(renderTexHeap && computeTexHeap && renderUseResHeap && renderBufHeap,
            "dm31 allocate encoder probe heaps");

    bool renderTexBeforePool = false;
    bool computeTexBeforePool = false;
    bool renderUseResBeforePool = false;
    bool renderBufBeforePool = false;
    NSUInteger computeUsedBeforePool = 0;
    NSUInteger renderUseResUsedBeforePool = 0;
    NSUInteger renderBufUsedBeforePool = 0;

    @autoreleasepool {
        // 1. Plain render color attachment + setFragmentTexture (CA's hot path).
        {
            id<MTLTexture> t1 = [renderTexHeap newTextureWithDescriptor:fullDesc];
            require(t1 != nil, "dm31 probe render-tex T1");
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = t1;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
            [enc setFragmentTexture:t1 atIndex:0];
            [enc endEncoding];
            pass.colorAttachments[0].texture = nil;
            [cb commit];
            [cb waitUntilCompleted];
            t1 = nil;
            id<MTLTexture> t2 = [renderTexHeap newTextureWithDescriptor:fullDesc];
            renderTexBeforePool = (t2 != nil);
            t2 = nil;
        }

        // 2. Compute encoder setTexture:atIndex: without inner @autoreleasepool.
        {
            id<MTLTexture> t1 = [computeTexHeap newTextureWithDescriptor:fullDesc];
            require(t1 != nil, "dm31 probe compute-tex T1");
            observed.computeT1 = uintptr_t((__bridge const void*)t1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setTexture:t1 atIndex:0];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            t1 = nil;
            computeUsedBeforePool = computeTexHeap.usedSize;
            id<MTLTexture> t2 = [computeTexHeap newTextureWithDescriptor:fullDesc];
            computeTexBeforePool = (t2 != nil);
            t2 = nil;
        }

        // 3. Render encoder useResource:usage:stages: without inner @autoreleasepool.
        {
            id<MTLTexture> t1 = [renderUseResHeap newTextureWithDescriptor:fullDesc];
            require(t1 != nil, "dm31 probe render-useResource T1");
            observed.renderUseResT1 = uintptr_t((__bridge const void*)t1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = dummyColor;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
            [enc useResource:t1 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
            [enc endEncoding];
            pass.colorAttachments[0].texture = nil;
            [cb commit];
            [cb waitUntilCompleted];
            t1 = nil;
            renderUseResUsedBeforePool = renderUseResHeap.usedSize;
            id<MTLTexture> t2 = [renderUseResHeap newTextureWithDescriptor:fullDesc];
            renderUseResBeforePool = (t2 != nil);
            t2 = nil;
        }

        // 4. Render encoder setVertexBuffer: without inner @autoreleasepool. The ended encoder names the buffer no more.
        {
            id<MTLBuffer> b1 = [renderBufHeap newBufferWithLength:kExpectedTexSize
                                                          options:MTLResourceStorageModePrivate];
            require(b1 != nil, "dm31 probe render-buf B1");
            observed.renderB1 = uintptr_t((__bridge const void*)b1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = dummyColor;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
            [enc setVertexBuffer:b1 offset:0 atIndex:0];
            [enc endEncoding];
            pass.colorAttachments[0].texture = nil;
            [cb commit];
            [cb waitUntilCompleted];
            b1 = nil;
            renderBufUsedBeforePool = renderBufHeap.usedSize;
            id<MTLBuffer> b2 = [renderBufHeap newBufferWithLength:kExpectedTexSize
                                                          options:MTLResourceStorageModePrivate];
            renderBufBeforePool = (b2 != nil);
            b2 = nil;
        }
    } // Outer @autoreleasepool drains here.

    // Plain render attachment + fragment texture path must never pin past waitUntilCompleted.
    require(renderTexBeforePool && renderTexHeap.usedSize == 0,
            "dm31 plain render attachment/fragment texture must release before pool drain");
    require(renderBufBeforePool && renderBufUsedBeforePool == 0,
            "dm31 a render encoder's vertex buffer must release before pool drain");

    // After outer pool drain, every heap must be completely empty and reusable.
    require(computeTexHeap.usedSize == 0 && renderUseResHeap.usedSize == 0 && renderBufHeap.usedSize == 0,
            "dm31 outer autoreleasepool drain frees encoder-retained heap ranges");
    id<MTLTexture> computeAfter = [computeTexHeap newTextureWithDescriptor:fullDesc];
    id<MTLTexture> useResAfter = [renderUseResHeap newTextureWithDescriptor:fullDesc];
    id<MTLBuffer> bufAfter = [renderBufHeap newBufferWithLength:kExpectedTexSize
                                                        options:MTLResourceStorageModePrivate];
    require(computeAfter != nil && useResAfter != nil && bufAfter != nil,
            "dm31 all heaps accept second 27.3 MB allocation after pool drain");
    computeAfter = nil;
    useResAfter = nil;
    bufAfter = nil;

    printf("login-wallpaper-encoder-probe render_tex=%d compute_tex=%d(used=%lu) "
           "render_useres=%d(used=%lu) render_buf=%d(used=%lu) after_pool_all_fit=1\n",
           int(renderTexBeforePool),
           int(computeTexBeforePool), (unsigned long)computeUsedBeforePool,
           int(renderUseResBeforePool), (unsigned long)renderUseResUsedBeforePool,
           int(renderBufBeforePool), (unsigned long)renderBufUsedBeforePool);
}

void verifyArmedHeapTrace(const char* outputPath, const ObservedHolders& observed)
{
    FILE* file = std::fopen(outputPath, "rb");
    require(file != nullptr, "dm31 open armed heap trace output");
    std::vector<std::string> lines;
    char buf[1024];
    while (std::fgets(buf, sizeof(buf), file)) {
        std::string line(buf);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
            line.pop_back();
        lines.push_back(std::move(line));
    }
    std::fclose(file);

    auto hasLine = [&](std::string_view prefix, std::string_view needle1,
                       std::string_view needle2 = {}, std::string_view needle3 = {}) {
        return std::ranges::any_of(lines, [&](const std::string& line) {
            return line.starts_with(prefix) &&
                   line.find(needle1) != std::string::npos &&
                   (needle2.empty() || line.find(needle2) != std::string::npos) &&
                   (needle3.empty() || line.find(needle3) != std::string::npos);
        });
    };
    auto ptrToken = [](uintptr_t ptr) {
        char out[32];
        std::snprintf(out, sizeof(out), "res=0x%lx ", (unsigned long)ptr);
        return std::string(out);
    };

    require(hasLine("capture pid=", " heap=1"), "dm31 trace header reports heap=1");
    require(hasLine("heap-new ", "size=28311552", "+0x"), "dm31 trace logs newHeapWithDescriptor + caller");
    require(hasLine("heap-place ", "dims=3200x2136 fmt=80", "size=27340800"), "dm31 trace logs >=1MiB placement");
    require(hasLine("heap-aliasable ", "dims=3200x2136 fmt=80", "freed=1"), "dm31 trace logs makeAliasable");
    require(hasLine("heap-dealloc ", "dims=3200x2136 fmt=80"), "dm31 trace logs resource dealloc");
    require(hasLine("heap-lease-release ", "reason=makeAliasable"), "dm31 trace logs aliasable lease release");
    require(hasLine("heap-lease-release ", "reason=dtor"), "dm31 trace logs dtor lease release");

    // Verify every refusal block names the exact occupied T1/B1 pointer and holder on the same row.
    require(hasLine("heap-refusal-range ", ptrToken(observed.pad1BootT1),
                    "offset=0x3c000(245760)", "holder=external"),
            "dm31 refusal block names pad1-boot T1 at 0x3c000 with holder=external");
    require(hasLine("heap-refusal-range ", ptrToken(observed.inFlightT1),
                    "inflight_cb=1(", "holder=inflight_cb"),
            "dm31 refusal block names offset-0 T1 with holder=inflight_cb");
    require(hasLine("heap-refusal-range ", ptrToken(observed.computeT1),
                    "ended_encoder=1(compute:_textures[0])", "holder=ended_encoder"),
            "dm31 refusal block names compute T1 with ended_encoder=1(compute:_textures[0])");
    require(hasLine("heap-refusal-range ", ptrToken(observed.renderUseResT1),
                    "ended_encoder=1(render:directStageResources[fs](res))", "holder=ended_encoder"),
            "dm31 refusal block names render useResource T1 with ended_encoder=1(render:directStageResources[fs](res))");
    require(!hasLine("heap-refusal-range ", ptrToken(observed.renderB1)),
            "dm31 render vertex buffer B1 is in no refusal block");

    for (const auto& line : lines) {
        if (line.starts_with("heap-refusal-"))
            printf("dm31-trace: %s\n", line.c_str());
    }
}

} // namespace dm31Fixture

static void dm31(id<MTLDevice> device, char** argv)
{
    (void)argv;
    using namespace dm31Fixture;
    ObservedHolders observed;
    pad1BootPrefixLayout(device, observed);
    pad2AndLockOffset0Layout(device, observed);
    sameFrameCoreAnimationPool(device);
    encoderPostEndEncodingRetention(device, observed);
    const char* outPath = std::getenv("PIANO_DIRECT_TRACE_OUTPUT");
    const char* triggerPath = std::getenv("PIANO_DIRECT_TRACE_TRIGGER");
    if (outPath && *outPath && triggerPath && *triggerPath && access(triggerPath, R_OK) == 0) {
        verifyArmedHeapTrace(outPath, observed);
    }
    puts("WindowServer 28,311,552-byte login-wallpaper heap reproducer passed");
}
