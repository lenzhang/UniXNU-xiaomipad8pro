/* SPDX-License-Identifier: MIT */
// dm-119: WindowServer partial (damage-only) redraw across rotating IOSurface
// swap targets A and B (Candidates 1, 2, 3):
//   1A: Swap rotation A, B, A with loadAction=Load, scissor=R only, real
//       IOSurface targets, WS::SurfacePool release/re-import, in-place icon
//       updates (CPU IOSurface write, replaceRegion, blit, no-copy VM remap).
//   1B: Staged linear edge targets (non-64B pitch IOSurfaces) with load=Load
//       and in-flight execution-time ordering across A, B, A.
//   1C: Writable repacked IOSurface compute shadow followed by partial-redraw
//       render passes sampling the updated surface into A and B.
//   1D: Automatic MTLHeap intermediate lifetime across alternating swap A/B
//       while Frame 1 is still in flight.
//   2A: In-place replaceRegion on both linear and UBWC (GPU-optimized) shared
//       textures after first use, then partial redraws A, B, A.
//   2B: Same-pass shader pending-write discharge across distinct overlapping
//       host-span no-copy imports (shares_backing / fad30420c).
//   3 : Multi-chunk split_pass (>128 scissored draws) with loadAction=Load on
//       swap A plus empty-draw / non-empty-draw damage preservation.

namespace dm119Fixture {

constexpr uint32_t kBgA = 0xff112233u;
constexpr uint32_t kBgB = 0xff445566u;
constexpr uint32_t kBlack = 0xff000000u;
constexpr uint32_t kGreen1 = 0xff00ff00u;
constexpr uint32_t kGreen2 = 0xff00ee11u;
constexpr uint32_t kGreen3 = 0xff00dd22u;
constexpr uint32_t kBlue = 0xff22cc44u;
constexpr uint32_t kHeapF1 = 0xff00aa55u;
constexpr uint32_t kHeapF2 = 0xdeadbeefu;

struct Rect {
    uint32_t x, y, w, h;
};

struct PassAudit {
    unsigned renderSubmits = 0;
    unsigned clearEvents = 0;
    unsigned mrtWrites = 0;
    uint64_t lastMrtBase = 0;
    uint32_t lastMrtPitch = 0;
    bool allMrtMatch = true;
    uint64_t expectedMrtBase = 0;
    bool sawScissor = false;
    uint32_t scissorTL = 0;
    uint32_t scissorBR = 0;
    unsigned drawCcuClean = 0;
    unsigned drawCacheClean = 0;
    unsigned drawCacheInv = 0;
    unsigned drawWfi = 0;
    unsigned drawCcuBeforeLastDraw = 0;
    unsigned drawWfiBeforeLastDraw = 0;
    unsigned drawsSeen = 0;
};

struct ShadowSim {
    unsigned width = 0, height = 0, pitch = 0, calls = 0;
    uint32_t fillPixel = 0;
};
static ShadowSim gShadowSim;

void simulateShadowFill(const detail::MockDispatch& dispatch)
{
    ++gShadowSim.calls;
    const size_t rowBytes = size_t(gShadowSim.width) * 4u;
    for (const auto& image : dispatch.images) {
        if (image.width != gShadowSim.width || image.height != gShadowSim.height ||
            image.row_bytes == gShadowSim.pitch)
            continue;
        auto* bytes = const_cast<std::byte*>(image.bytes.data());
        for (unsigned y = 0; y < gShadowSim.height; ++y) {
            auto* row = reinterpret_cast<uint32_t*>(bytes + size_t(y) * image.row_bytes);
            for (unsigned x = 0; x < gShadowSim.width; ++x)
                row[x] = gShadowSim.fillPixel;
        }
    }
}

uint64_t textureGpuAddress(id<MTLTexture> texture)
{
    SEL sel = sel_registerName("virtualAddress");
    require([texture respondsToSelector:sel], "dm119 texture exposes virtualAddress");
    return uintptr_t(((void* (*)(id, SEL))objc_msgSend)(texture, sel));
}

uint64_t fragmentDescriptorBase()
{
    const auto stats = readStats();
    const auto& d = stats.fragmentDescriptor;
    return (uint64_t(d[1] & 0x1ffffu) << 32) | d[0];
}

IOSurfaceRef makeBgraSurface(unsigned width, unsigned height, size_t bpr, size_t extraBytes = 0)
{
    auto plane = @{
        (__bridge NSString*)kIOSurfacePlaneWidth: @(width),
        (__bridge NSString*)kIOSurfacePlaneHeight: @(height),
        (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(bpr),
        (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @4,
        (__bridge NSString*)kIOSurfacePlaneOffset: @0,
        (__bridge NSString*)kIOSurfacePlaneSize: @(bpr * height),
    };
    auto props = @{
        (__bridge NSString*)kIOSurfaceWidth: @(width),
        (__bridge NSString*)kIOSurfaceHeight: @(height),
        (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
        (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA'),
        (__bridge NSString*)kIOSurfaceAllocSize: @(bpr * height + extraBytes),
        (__bridge NSString*)kIOSurfacePlaneInfo: @[plane],
    };
    auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    require(surface && IOSurfaceGetBaseAddress(surface) && IOSurfaceGetBytesPerRowOfPlane(surface, 0) == bpr,
            "dm119 create BGRA IOSurface");
    return surface;
}

size_t surfaceBytesPerRow(IOSurfaceRef surface)
{
    return IOSurfaceGetPlaneCount(surface) ? IOSurfaceGetBytesPerRowOfPlane(surface, 0)
                                           : IOSurfaceGetBytesPerRow(surface);
}

void fillSurface(IOSurfaceRef surface, uint32_t bg, Rect r, uint32_t inside, uint8_t guard = 0)
{
    require(IOSurfaceLock(surface, 0, nullptr) == kIOReturnSuccess, "dm119 lock IOSurface for fill");
    const size_t w = IOSurfaceGetWidth(surface);
    const size_t h = IOSurfaceGetHeight(surface);
    const size_t bpr = surfaceBytesPerRow(surface);
    const size_t alloc = IOSurfaceGetAllocSize(surface);
    auto* base = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(surface));
    if (guard)
        std::memset(base, guard, alloc);
    for (size_t y = 0; y < h; ++y) {
        auto* row = reinterpret_cast<uint32_t*>(base + y * bpr);
        for (size_t x = 0; x < w; ++x) {
            const bool inR = x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
            row[x] = inR ? inside : bg;
        }
    }
    require(IOSurfaceUnlock(surface, 0, nullptr) == kIOReturnSuccess, "dm119 unlock IOSurface after fill");
}

void fillSurfaceSolid(IOSurfaceRef surface, uint32_t color)
{
    fillSurface(surface, color, {0, 0, 0, 0}, color);
}

bool checkSurfaceRegions(IOSurfaceRef surface, uint32_t expectedBg, Rect r, uint32_t expectedInside,
                         const char* tag, bool checkGuard = false, uint8_t guard = 0)
{
    require(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess, "dm119 lock IOSurface for check");
    const size_t w = IOSurfaceGetWidth(surface);
    const size_t h = IOSurfaceGetHeight(surface);
    const size_t bpr = surfaceBytesPerRow(surface);
    const size_t alloc = IOSurfaceGetAllocSize(surface);
    const auto* base = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surface));
    bool ok = true;
    for (size_t y = 0; y < h && ok; ++y) {
        const auto* row = reinterpret_cast<const uint32_t*>(base + y * bpr);
        for (size_t x = 0; x < w; ++x) {
            const bool inR = x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
            const uint32_t want = inR ? expectedInside : expectedBg;
            if (row[x] != want) {
                fprintf(stderr, "dm119 %s pixel mismatch at (%zu,%zu) inR=%d got=0x%08x want=0x%08x\n",
                        tag, x, y, int(inR), row[x], want);
                ok = false;
                break;
            }
        }
    }
    if (ok && checkGuard) {
        for (size_t i = h * bpr; i < alloc; ++i) {
            if (base[i] != guard) {
                fprintf(stderr, "dm119 %s guard byte clobbered at offset %zu got=0x%02x want=0x%02x\n",
                        tag, i, base[i], guard);
                ok = false;
                break;
            }
        }
    }
    require(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess, "dm119 unlock IOSurface after check");
    return ok;
}

PassAudit auditRenderSlice(const std::vector<dm05Fixture::Record>& trace, size_t startIndex,
                           uint64_t expectedMrtBase)
{
    PassAudit audit;
    audit.expectedMrtBase = expectedMrtBase;
    for (size_t idx = startIndex; idx < trace.size(); ++idx) {
        const auto& rec = trace[idx];
        if (rec.meta.kind == uint32_t(DMTraceKind::attempt) && rec.meta.engine == uint32_t(DirectHostOp::render))
            ++audit.renderSubmits;
        if (rec.meta.kind != uint32_t(DMTraceKind::ib) || rec.data.empty() || rec.data.size() % 4 != 0)
            continue;
        std::vector<uint32_t> words(rec.data.size() / 4);
        std::memcpy(words.data(), rec.data.data(), rec.data.size());
        const bool isChild = rec.payload.parentOffset != 0;
        uint32_t mrtLo = 0, mrtHi = 0, mrtPitch = 0;
        bool sawMrtLo = false, sawMrtHi = false;
        unsigned pendingCcu = 0, pendingWfi = 0;
        for (size_t i = 0; i < words.size();) {
            const uint32_t hdr = words[i++];
            const bool isReg = pkt_is_type4(hdr);
            const uint32_t count = isReg ? type4_pkt_size(hdr) : type7_pkt_size(hdr);
            if (count > words.size() - i)
                break;
            if (isReg) {
                const uint32_t baseReg = type4_pkt_offset(hdr);
                for (uint32_t j = 0; j < count; ++j) {
                    const uint32_t reg = baseReg + j;
                    const uint32_t val = words[i + j];
                    if (reg == REG_A6XX_RB_MRT_PITCH(0)) {
                        mrtPitch = val * 64u;
                    } else if (reg == REG_A6XX_RB_MRT_PITCH(0) + 2) {
                        mrtLo = val;
                        sawMrtLo = true;
                    } else if (reg == REG_A6XX_RB_MRT_PITCH(0) + 3) {
                        mrtHi = val;
                        sawMrtHi = true;
                        if (sawMrtLo) {
                            const uint64_t addr = uint64_t(mrtLo) | (uint64_t(mrtHi) << 32);
                            if (addr != 0) {
                                ++audit.mrtWrites;
                                audit.lastMrtBase = addr;
                                audit.lastMrtPitch = mrtPitch;
                                if (expectedMrtBase && addr != expectedMrtBase)
                                    audit.allMrtMatch = false;
                            }
                            sawMrtLo = sawMrtHi = false;
                        }
                    } else if (reg == REG_A6XX_RB_RESOLVE_OPERATION) {
                        const uint32_t opType = val & A6XX_RB_RESOLVE_OPERATION_TYPE__MASK;
                        if (opType == A6XX_RB_RESOLVE_OPERATION_TYPE(BLIT_EVENT_CLEAR))
                            ++audit.clearEvents;
                    } else if (reg == 0x8240u) { // GRAS_SC_SCREEN_SCISSOR[0].TL
                        audit.scissorTL = val;
                        audit.sawScissor = true;
                    } else if (reg == 0x8241u) { // GRAS_SC_SCREEN_SCISSOR[0].BR
                        audit.scissorBR = val;
                    }
                }
            } else {
                const uint32_t opcode = cp_type7_opcode(hdr);
                if (isChild) {
                    if (opcode == CP_EVENT_WRITE7 && count >= 1) {
                        const uint32_t ev = words[i] & 0xffu;
                        if (ev == CCU_CLEAN_COLOR) { ++audit.drawCcuClean; ++pendingCcu; }
                        else if (ev == CACHE_CLEAN) ++audit.drawCacheClean;
                        else if (ev == CACHE_INVALIDATE7) ++audit.drawCacheInv;
                    } else if (opcode == CP_WAIT_FOR_IDLE) {
                        ++audit.drawWfi;
                        ++pendingWfi;
                    } else if (opcode == CP_DRAW_INDX_OFFSET || opcode == CP_DRAW_INDIRECT ||
                               opcode == CP_DRAW_INDX_INDIRECT) {
                        ++audit.drawsSeen;
                        audit.drawCcuBeforeLastDraw += pendingCcu;
                        audit.drawWfiBeforeLastDraw += pendingWfi;
                        pendingCcu = 0;
                        pendingWfi = 0;
                    }
                }
            }
            i += count;
        }
    }
    return audit;
}

id<MTLTexture> importBgra(id<MTLDevice> device, IOSurfaceRef surface, MTLTextureUsage usage)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:IOSurfaceGetWidth(surface)
                                                                   height:IOSurfaceGetHeight(surface)
                                                                mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = usage;
    return [device newTextureWithDescriptor:desc iosurface:surface plane:0];
}

void encodeTexturedPartialDraw(id<MTLCommandBuffer> cb, id<MTLRenderPipelineState> pipe,
                               id<MTLBuffer> vertex, id<MTLSamplerState> sampler,
                               id<MTLTexture> target, id<MTLTexture> source, Rect r)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto enc = [cb renderCommandEncoderWithDescriptor:pass];
    require(enc != nil, cb.error.localizedDescription.UTF8String ?: "dm119 create render encoder");
    [enc setRenderPipelineState:pipe];
    [enc setViewport:MTLViewport{0, 0, double(target.width), double(target.height), 0, 1}];
    [enc setScissorRect:MTLScissorRect{r.x, r.y, r.w, r.h}];
    [enc setVertexBuffer:vertex offset:0 atIndex:0];
    const std::array<float, 4> offset{}, tint{1.f, 1.f, 1.f, 1.f};
    [enc setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
    [enc setFragmentBytes:tint.data() length:sizeof(tint) atIndex:4];
    [enc setFragmentTexture:source atIndex:0];
    [enc setFragmentSamplerState:sampler atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
}

void encodePartialBlit(id<MTLCommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> dst, Rect r)
{
    auto blit = [cb blitCommandEncoder];
    require(blit != nil, "dm119 create blit encoder");
    [blit copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(r.w, r.h, 1)
                toTexture:dst destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(r.x, r.y, 0)];
    [blit endEncoding];
}

bool subtest1A_swapLoadRotate(id<MTLDevice> device, id<MTLLibrary> shaders)
{
    constexpr unsigned W = 256, H = 128;
    constexpr Rect R{32, 24, 64, 48};
    const uint32_t wantTL = R.x | (R.y << 16);
    const uint32_t wantBR = (R.x + R.w - 1) | ((R.y + R.h - 1) << 16);

    IOSurfaceRef surfA = makeBgraSurface(W, H, W * 4);
    IOSurfaceRef surfB = makeBgraSurface(W, H, W * 4);
    IOSurfaceRef surfIcon = makeBgraSurface(R.w, R.h, R.w * 4);
    fillSurface(surfA, kBgA, R, kBlack);
    fillSurface(surfB, kBgB, R, kBlack);
    fillSurfaceSolid(surfIcon, kBlack);

    bool ok = true;
    auto queue = [device newCommandQueue];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto pipe = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    auto* sampDesc = [MTLSamplerDescriptor new];
    sampDesc.minFilter = MTLSamplerMinMagFilterNearest;
    sampDesc.magFilter = MTLSamplerMinMagFilterNearest;
    auto sampler = [device newSamplerStateWithDescriptor:sampDesc];
    constexpr auto rwUsage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;

    const auto cacheBase = [(id)device directIOSurfaceImportCacheCount];
    // Frame 1: draw black into R on A and B, verify load=Load (zero clears), real IOVAs, scissor R.
    @autoreleasepool {
        auto texA = importBgra(device, surfA, rwUsage);
        auto texB = importBgra(device, surfB, rwUsage);
        auto texIcon = importBgra(device, surfIcon, MTLTextureUsageShaderRead);
        require(texA && texB && texIcon, "dm119 1A import Frame 1 surfaces");
        const uint64_t iovaA = textureGpuAddress(texA);
        const uint64_t iovaB = textureGpuAddress(texB);
        const uint64_t iovaIcon = textureGpuAddress(texIcon);
        if (iovaA == iovaB || IOSurfaceIsInUse(surfA) || IOSurfaceIsInUse(surfB)) {
            fprintf(stderr, "dm119 [1A] FAIL: distinct IOVAs or in-use on import violated\n");
            ok = false;
        }
        for (int s = 0; s < 2; ++s) {
            id<MTLTexture> target = s == 0 ? texA : texB;
            IOSurfaceRef surf = s == 0 ? surfA : surfB;
            const uint64_t wantIova = s == 0 ? iovaA : iovaB;
            const size_t t0 = dm05Fixture::readTrace().size();
            auto cb = [queue commandBuffer];
            encodeTexturedPartialDraw(cb, pipe, vertex, sampler, target, texIcon, R);
            finish(cb);
            const auto audit = auditRenderSlice(dm05Fixture::readTrace(), t0, wantIova);
            const uint64_t fragBase = fragmentDescriptorBase();
            if (audit.renderSubmits != 1 || audit.clearEvents != 0 || audit.mrtWrites == 0 ||
                !audit.allMrtMatch || audit.lastMrtPitch != W * 4 || !audit.sawScissor ||
                audit.scissorTL != wantTL || audit.scissorBR != wantBR || fragBase != iovaIcon ||
                IOSurfaceIsInUse(surf)) {
                fprintf(stderr, "dm119 [1A] FAIL frame1 surf=%d submits=%u clears=%u mrtMatch=%d pitch=%u sc=%08x/%08x frag=0x%llx/0x%llx inUse=%d\n",
                        s, audit.renderSubmits, audit.clearEvents, int(audit.allMrtMatch), audit.lastMrtPitch,
                        audit.scissorTL, audit.scissorBR, (unsigned long long)fragBase,
                        (unsigned long long)iovaIcon, int(IOSurfaceIsInUse(surf)));
                ok = false;
            }
        }
    }
    if ([(id)device directIOSurfaceImportCacheCount] != cacheBase) {
        fprintf(stderr, "dm119 [1A] FAIL: surface import cache leaked after wrapper release\n");
        ok = false;
    }

    // Re-import A, B, Icon (models WS::SurfacePool recycling), then arrive content via:
    // (1) CPU IOSurface write -> partial redraw A
    // (2) replaceRegion -> partial redraw B
    // (3) blit + overwritten newBufferWithBytesNoCopy VM object -> partial redraw A
    @autoreleasepool {
        auto texA = importBgra(device, surfA, rwUsage);
        auto texB = importBgra(device, surfB, rwUsage);
        auto texIcon = importBgra(device, surfIcon, MTLTextureUsageShaderRead);
        const uint64_t iovaA = textureGpuAddress(texA);
        const uint64_t iovaB = textureGpuAddress(texB);
        const uint64_t iovaIcon = textureGpuAddress(texIcon);

        // Pass A1: CPU IOSurface update -> green1
        fillSurfaceSolid(surfIcon, kGreen1);
        {
            const size_t t0 = dm05Fixture::readTrace().size();
            auto cb = [queue commandBuffer];
            encodeTexturedPartialDraw(cb, pipe, vertex, sampler, texA, texIcon, R);
            encodePartialBlit(cb, texIcon, texA, R);
            finish(cb);
            const auto audit = auditRenderSlice(dm05Fixture::readTrace(), t0, iovaA);
            const uint32_t livePixel = *static_cast<const uint32_t*>(IOSurfaceGetBaseAddress(surfIcon));
            if (audit.clearEvents != 0 || !audit.allMrtMatch || audit.scissorTL != wantTL ||
                audit.scissorBR != wantBR || fragmentDescriptorBase() != iovaIcon || livePixel != kGreen1) {
                fprintf(stderr, "dm119 [1A] FAIL pass A1 PM4/descriptor check\n");
                ok = false;
            }
            ok &= checkSurfaceRegions(surfA, kBgA, R, kGreen1, "1A-A1-surfA");
            ok &= checkSurfaceRegions(surfB, kBgB, R, kBlack, "1A-A1-surfB-untouched");
        }

        // Pass B1: replaceRegion in-place update -> green2
        {
            std::vector<uint32_t> green2(R.w * R.h, kGreen2);
            [texIcon replaceRegion:MTLRegionMake2D(0, 0, R.w, R.h) mipmapLevel:0
                         withBytes:green2.data() bytesPerRow:R.w * 4];
            const size_t t0 = dm05Fixture::readTrace().size();
            auto cb = [queue commandBuffer];
            encodeTexturedPartialDraw(cb, pipe, vertex, sampler, texB, texIcon, R);
            encodePartialBlit(cb, texIcon, texB, R);
            finish(cb);
            const auto audit = auditRenderSlice(dm05Fixture::readTrace(), t0, iovaB);
            const uint32_t livePixel = *static_cast<const uint32_t*>(IOSurfaceGetBaseAddress(surfIcon));
            if (audit.clearEvents != 0 || !audit.allMrtMatch || audit.scissorTL != wantTL ||
                audit.scissorBR != wantBR || fragmentDescriptorBase() != iovaIcon || livePixel != kGreen2) {
                fprintf(stderr, "dm119 [1A] FAIL pass B1 PM4/descriptor check\n");
                ok = false;
            }
            ok &= checkSurfaceRegions(surfB, kBgB, R, kGreen2, "1A-B1-surfB");
            ok &= checkSurfaceRegions(surfA, kBgA, R, kGreen1, "1A-B1-surfA-untouched");
        }

        // Pass A2: new layer image via no-copy VM object replacement at the SAME virtual address
        // (exercises DirectNoCopyImports 7e16ce91d) + blit update -> blue
        {
            const size_t imgBytes = ((size_t(R.w) * R.h * 4 + vm_page_size - 1) & ~(vm_page_size - 1));
            mach_vm_address_t addr = 0;
            mach_port_t entry = MACH_PORT_NULL;
            memory_object_size_t extent = imgBytes;
            require(mach_make_memory_entry_64(mach_task_self(), &extent, 0, MAP_MEM_NAMED_CREATE | VM_PROT_DEFAULT,
                                              &entry, MACH_PORT_NULL) == KERN_SUCCESS, "dm119 1A named entry");
            require(mach_vm_map(mach_task_self(), &addr, extent, 0, VM_FLAGS_ANYWHERE, entry, 0, false,
                                VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_NONE) == KERN_SUCCESS, "dm119 1A map");
            mach_port_deallocate(mach_task_self(), entry);

            auto fillAddr = [&](uint32_t px) {
                auto* p = reinterpret_cast<uint32_t*>(addr);
                std::fill(p, p + R.w * R.h, px);
            };
            fillAddr(kBlack);
            uint64_t oldNoCopyIova = 0;
            @autoreleasepool {
                auto buf = [device newBufferWithBytesNoCopy:reinterpret_cast<void*>(addr)
                                                     length:imgBytes options:shared deallocator:nil];
                require(buf != nil, "dm119 1A initial no-copy import");
                oldNoCopyIova = buf.gpuAddress;
                auto* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                              width:R.w height:R.h mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                td.usage = MTLTextureUsageShaderRead;
                auto layerTex = [buf newTextureWithDescriptor:td offset:0 bytesPerRow:R.w * 4];
                auto cb = [queue commandBuffer];
                encodeTexturedPartialDraw(cb, pipe, vertex, sampler, texA, layerTex, R);
                finish(cb);
            }
            // Replace the VM object at the SAME virtual address with bright blue content.
            const auto fixedAddr = addr;
            require(mach_vm_allocate(mach_task_self(), &addr, imgBytes, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE) == KERN_SUCCESS &&
                    addr == fixedAddr, "dm119 1A overwrite VM object at same VA");
            fillAddr(kBlue);
            @autoreleasepool {
                auto buf = [device newBufferWithBytesNoCopy:reinterpret_cast<void*>(addr)
                                                     length:imgBytes options:shared deallocator:nil];
                require(buf != nil, "dm119 1A replacement no-copy import");
                auto* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                              width:R.w height:R.h mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                td.usage = MTLTextureUsageShaderRead;
                auto layerTex = [buf newTextureWithDescriptor:td offset:0 bytesPerRow:R.w * 4];
                const size_t t0 = dm05Fixture::readTrace().size();
                auto cb = [queue commandBuffer];
                encodeTexturedPartialDraw(cb, pipe, vertex, sampler, texA, layerTex, R);
                encodePartialBlit(cb, layerTex, texA, R);
                finish(cb);
                const auto audit = auditRenderSlice(dm05Fixture::readTrace(), t0, iovaA);
                const uint32_t saw = *static_cast<const uint32_t*>(buf.contents);
                if (audit.clearEvents != 0 || !audit.allMrtMatch ||
                    fragmentDescriptorBase() != buf.gpuAddress || saw != kBlue) {
                    fprintf(stderr, "dm119 [1A] FAIL pass A2 no-copy replacement old=0x%llx new=0x%llx frag=0x%llx px=0x%08x\n",
                            (unsigned long long)oldNoCopyIova, (unsigned long long)buf.gpuAddress,
                            (unsigned long long)fragmentDescriptorBase(), saw);
                    ok = false;
                }
            }
            mach_vm_deallocate(mach_task_self(), addr, imgBytes);
            ok &= checkSurfaceRegions(surfA, kBgA, R, kBlue, "1A-A2-surfA");
            ok &= checkSurfaceRegions(surfB, kBgB, R, kGreen2, "1A-A2-surfB-untouched");
        }
    }

    CFRelease(surfA);
    CFRelease(surfB);
    CFRelease(surfIcon);
    printf("dm119 [1A] swap-load-rotate: %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

bool subtest1B_stagedEdgeLoad(id<MTLDevice> device, id<MTLLibrary> shaders)
{
    // 20x12 BGRA with bpr=80 (16B-aligned, NOT 64B-aligned) triggers stage_edges on render!
    constexpr unsigned W = 20, H = 12;
    constexpr size_t bpr = 80;
    constexpr Rect R{4, 2, 8, 6};
    constexpr uint8_t kGuard = 0x6du;
    IOSurfaceRef surfA = makeBgraSurface(W, H, bpr, 256);
    IOSurfaceRef surfB = makeBgraSurface(W, H, bpr, 256);
    IOSurfaceRef surfIcon = makeBgraSurface(R.w, R.h, R.w * 4);
    fillSurface(surfA, kBgA, R, kBlack, kGuard);
    fillSurface(surfB, kBgB, R, kBlack, kGuard);
    fillSurfaceSolid(surfIcon, kGreen1);

    bool ok = true;
    auto queue = [device newCommandQueue];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto pipe = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    constexpr auto rwUsage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;

    @autoreleasepool {
        auto texA = importBgra(device, surfA, rwUsage);
        auto texB = importBgra(device, surfB, rwUsage);
        auto texIcon = importBgra(device, surfIcon, MTLTextureUsageShaderRead);
        if (!texA || !texB || !texIcon) {
            fprintf(stderr, "dm119 [1B] FAIL: refused 80-byte-pitch render IOSurface\n");
            ok = false;
        } else {
            // Same command buffer: Blit green into R of A, then loadAction=Load render pass on A.
            // stage_edges MUST upload at execution time (after blit), not encode time (when R was black),
            // so commands.after writes back green inside R and preserves kBgA outside R + kGuard tail.
            auto cb = [queue commandBuffer];
            encodePartialBlit(cb, texIcon, texA, R);
            encodeTexturedPartialDraw(cb, pipe, vertex, sampler, texA, texIcon, R);
            finish(cb);
            ok &= checkSurfaceRegions(surfA, kBgA, R, kGreen1, "1B-A-staged-load", true, kGuard);

            // Alternate to B with green2, then back to A with green3.
            fillSurfaceSolid(surfIcon, kGreen2);
            auto cbB = [queue commandBuffer];
            encodePartialBlit(cbB, texIcon, texB, R);
            encodeTexturedPartialDraw(cbB, pipe, vertex, sampler, texB, texIcon, R);
            finish(cbB);
            ok &= checkSurfaceRegions(surfB, kBgB, R, kGreen2, "1B-B-staged-load", true, kGuard);
            ok &= checkSurfaceRegions(surfA, kBgA, R, kGreen1, "1B-A-preserved-after-B", true, kGuard);

            fillSurfaceSolid(surfIcon, kGreen3);
            auto cbA2 = [queue commandBuffer];
            encodePartialBlit(cbA2, texIcon, texA, R);
            encodeTexturedPartialDraw(cbA2, pipe, vertex, sampler, texA, texIcon, R);
            finish(cbA2);
            ok &= checkSurfaceRegions(surfA, kBgA, R, kGreen3, "1B-A2-staged-load", true, kGuard);
            ok &= checkSurfaceRegions(surfB, kBgB, R, kGreen2, "1B-B-preserved-after-A2", true, kGuard);
        }
    }

    CFRelease(surfA);
    CFRelease(surfB);
    CFRelease(surfIcon);
    printf("dm119 [1B] staged-edge-load: %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

bool subtest1C_repackedWritableShadow(id<MTLDevice> device, id<MTLLibrary> shaders)
{
    // Non-64B pitch writable IOSurface icon (20x12, bpr=96): compute writes green into shadow,
    // then same command buffer partially composites it onto swap A (load=Load, scissor=R),
    // followed by swap B.
    constexpr unsigned W = 64, H = 64;
    constexpr unsigned iconW = 20, iconH = 12;
    constexpr size_t iconBpr = 96;
    constexpr Rect R{16, 16, iconW, iconH};

    IOSurfaceRef surfA = makeBgraSurface(W, H, W * 4);
    IOSurfaceRef surfB = makeBgraSurface(W, H, W * 4);
    IOSurfaceRef surfIcon = makeBgraSurface(iconW, iconH, iconBpr, 64);
    fillSurface(surfA, kBgA, R, kBlack);
    fillSurface(surfB, kBgB, R, kBlack);
    fillSurfaceSolid(surfIcon, kBlack);

    bool ok = true;
    NSString* src = @R"msl(
        #include <metal_stdlib>
        using namespace metal;
        kernel void paint_icon(texture2d<float, access::write> dst [[texture(0)]],
                               uint2 p [[thread_position_in_grid]]) {
            if (p.x < dst.get_width() && p.y < dst.get_height())
                dst.write(float4(0.0f, 1.0f, 0.0f, 1.0f), p);
        }
    )msl";
    NSError* error = nil;
    auto lib = [device newLibraryWithSource:src options:nil error:&error];
    auto cpipe = lib ? [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"paint_icon"] error:&error] : nil;
    require(cpipe != nil, error.localizedDescription.UTF8String ?: "dm119 1C compute pipeline");

    auto queue = [device newCommandQueue];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto rpipe = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];

    @autoreleasepool {
        auto texA = importBgra(device, surfA, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        auto texB = importBgra(device, surfB, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        auto texIcon = importBgra(device, surfIcon, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        if (!texIcon) {
            fprintf(stderr, "dm119 [1C] FAIL: writable 96B-pitch IOSurface texture creation returned nil\n");
            ok = false;
        } else {
            gShadowSim = ShadowSim{iconW, iconH, uint32_t(iconBpr), 0, kGreen1};
            auto setCompletion = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
            setCompletion(simulateShadowFill);

            auto cb = [queue commandBuffer];
            auto ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpipe];
            [ce setTexture:texIcon atIndex:0];
            [ce dispatchThreads:MTLSizeMake(iconW, iconH, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
            [ce endEncoding];
            // Same command buffer: blit icon into R of A and render-sample icon onto A (load=Load, scissor=R).
            encodePartialBlit(cb, texIcon, texA, R);
            encodeTexturedPartialDraw(cb, rpipe, vertex, sampler, texA, texIcon, R);
            [cb commit];
            [cb waitUntilCompleted];
            setCompletion(nullptr);

            if (cb.status != MTLCommandBufferStatusCompleted || cb.error || gShadowSim.calls == 0) {
                fprintf(stderr, "dm119 [1C] FAIL: compute+render CB status=%lu err=%s calls=%u\n",
                        (unsigned long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "-",
                        gShadowSim.calls);
                ok = false;
            } else {
                ok &= checkSurfaceRegions(surfIcon, kGreen1, {0, 0, iconW, iconH}, kGreen1, "1C-icon-writeback");
                ok &= checkSurfaceRegions(surfA, kBgA, R, kGreen1, "1C-surfA-saw-writeback");
                // Now rotate to B in a second command buffer.
                auto cbB = [queue commandBuffer];
                encodePartialBlit(cbB, texIcon, texB, R);
                encodeTexturedPartialDraw(cbB, rpipe, vertex, sampler, texB, texIcon, R);
                finish(cbB);
                ok &= checkSurfaceRegions(surfB, kBgB, R, kGreen1, "1C-surfB-saw-writeback");
            }
        }
    }

    CFRelease(surfA);
    CFRelease(surfB);
    CFRelease(surfIcon);
    printf("dm119 [1C] repacked-writable-shadow: %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

bool subtest1D_heapSwapLifetime(id<MTLDevice> device)
{
    constexpr unsigned W = 64, H = 64;
    constexpr Rect R{8, 8, 32, 32};
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:R.w height:R.h mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    desc.allowGPUOptimizedContents = NO;
    const auto sa = [device heapTextureSizeAndAlignWithDescriptor:desc];
    require(sa.size >= R.w * R.h * 4, "dm119 1D heap texture size");

    IOSurfaceRef surfA = makeBgraSurface(W, H, W * 4);
    IOSurfaceRef surfB = makeBgraSurface(W, H, W * 4);
    fillSurface(surfA, kBgA, R, kBlack);
    fillSurface(surfB, kBgB, R, kBlack);

    bool ok = true;
    @autoreleasepool {
        auto* hdesc = [MTLHeapDescriptor new];
        hdesc.type = MTLHeapTypeAutomatic;
        hdesc.storageMode = MTLStorageModeShared;
        hdesc.size = sa.size * 2;
        auto heap = [device newHeapWithDescriptor:hdesc];
        auto texA = importBgra(device, surfA, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        auto texB = importBgra(device, surfB, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        require(heap && texA && texB, "dm119 1D allocate heap and swap targets");

        auto queue = [device newCommandQueue];
        auto gate = [device newSharedEvent];
        std::vector<uint32_t> f1Pixels(R.w * R.h, kHeapF1);
        std::vector<uint32_t> f2Pixels(R.w * R.h, kHeapF2);

        uint64_t addrT1 = 0, addrT2 = 0;
        auto cb1 = [queue commandBufferWithUnretainedReferences];
        [cb1 encodeWaitForEvent:gate value:1];
        @autoreleasepool {
            id<MTLTexture> t1 = [heap newTextureWithDescriptor:desc];
            require(t1 != nil, "dm119 1D allocate T1");
            addrT1 = textureGpuAddress(t1);
            [t1 replaceRegion:MTLRegionMake2D(0, 0, R.w, R.h) mipmapLevel:0
                    withBytes:f1Pixels.data() bytesPerRow:R.w * 4];
            encodePartialBlit(cb1, t1, texA, R);
            [cb1 commit];
            t1 = nil;
        }

        auto cb2 = [queue commandBufferWithUnretainedReferences];
        @autoreleasepool {
            id<MTLTexture> t2 = [heap newTextureWithDescriptor:desc];
            require(t2 != nil, "dm119 1D allocate T2 in 2-slot heap");
            addrT2 = textureGpuAddress(t2);
            [t2 replaceRegion:MTLRegionMake2D(0, 0, R.w, R.h) mipmapLevel:0
                    withBytes:f2Pixels.data() bytesPerRow:R.w * 4];
            encodePartialBlit(cb2, t2, texB, R);
            [cb2 commit];
            t2 = nil;
        }

        gate.signaledValue = 1;
        [cb1 waitUntilCompleted];
        [cb2 waitUntilCompleted];
        if (cb1.status != MTLCommandBufferStatusCompleted || cb2.status != MTLCommandBufferStatusCompleted ||
            addrT1 == addrT2) {
            fprintf(stderr, "dm119 [1D] FAIL: heap aliasing addrT1=0x%llx addrT2=0x%llx cb1=%lu cb2=%lu\n",
                    (unsigned long long)addrT1, (unsigned long long)addrT2,
                    (unsigned long)cb1.status, (unsigned long)cb2.status);
            ok = false;
        }
        ok &= checkSurfaceRegions(surfA, kBgA, R, kHeapF1, "1D-surfA-no-heap-alias");
        ok &= checkSurfaceRegions(surfB, kBgB, R, kHeapF2, "1D-surfB-content");
    }

    CFRelease(surfA);
    CFRelease(surfB);
    printf("dm119 [1D] heap-swap-lifetime: %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

bool subtest2A_inplaceTextureUpdates(id<MTLDevice> device, id<MTLLibrary> shaders)
{
    constexpr unsigned W = 128, H = 128;
    constexpr Rect R{16, 16, 64, 64};
    IOSurfaceRef surfA = makeBgraSurface(W, H, W * 4);
    IOSurfaceRef surfB = makeBgraSurface(W, H, W * 4);
    fillSurface(surfA, kBgA, R, kBlack);
    fillSurface(surfB, kBgB, R, kBlack);

    bool ok = true;
    auto queue = [device newCommandQueue];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto pipe = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];

    @autoreleasepool {
        auto texA = importBgra(device, surfA, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        auto texB = importBgra(device, surfB, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

        // Both a GPU-optimized (UBWC-eligible) shared texture and a linear shared texture.
        for (int optimized = 0; optimized < 2; ++optimized) {
            auto* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                          width:R.w height:R.h mipmapped:NO];
            td.storageMode = MTLStorageModeShared;
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            td.allowGPUOptimizedContents = optimized ? YES : NO;
            auto layer = [device newTextureWithDescriptor:td];
            require(layer != nil, "dm119 2A allocate layer texture");
            if (optimized && ![(id)layer renderSurface:0 slice:0].flags.buffer) {
                fprintf(stderr, "dm119 [2A] FAIL: optimized texture did not choose UBWC layout\n");
                ok = false;
            }

            std::vector<uint32_t> black(R.w * R.h, kBlack);
            std::vector<uint32_t> green(R.w * R.h, kGreen1);
            [layer replaceRegion:MTLRegionMake2D(0, 0, R.w, R.h) mipmapLevel:0
                       withBytes:black.data() bytesPerRow:R.w * 4];

            // Frame 1: draw black into A and B.
            for (id<MTLTexture> t : {texA, texB}) {
                auto cb = [queue commandBuffer];
                encodeTexturedPartialDraw(cb, pipe, vertex, sampler, t, layer, R);
                finish(cb);
            }

            // Content arrives in place via replaceRegion.
            const auto beforeReplace = readStats();
            [layer replaceRegion:MTLRegionMake2D(0, 0, R.w, R.h) mipmapLevel:0
                       withBytes:green.data() bytesPerRow:R.w * 4];
            const auto afterReplace = readStats();
            if (optimized && afterReplace.blits <= beforeReplace.blits) {
                fprintf(stderr, "dm119 [2A] FAIL: UBWC replaceRegion did not run GPU copy_color (blits %u -> %u)\n",
                        beforeReplace.blits, afterReplace.blits);
                ok = false;
            }
            {
                std::vector<uint32_t> readback(R.w * R.h, 0u);
                [layer getBytes:readback.data() bytesPerRow:R.w * 4
                     fromRegion:MTLRegionMake2D(0, 0, R.w, R.h) mipmapLevel:0];
                if (readback != green) {
                    fprintf(stderr, "dm119 [2A] FAIL: opt=%d replaceRegion readback stale (got=0x%08x want=0x%08x)\n",
                            optimized, readback[0], kGreen1);
                    ok = false;
                }
            }

            // Partial redraws A, B, A with load=Load and scissor=R.
            for (int step = 0; step < 3; ++step) {
                id<MTLTexture> t = (step % 2 == 0) ? texA : texB;
                const uint64_t wantIova = textureGpuAddress(t);
                const size_t t0 = dm05Fixture::readTrace().size();
                auto cb = [queue commandBuffer];
                encodeTexturedPartialDraw(cb, pipe, vertex, sampler, t, layer, R);
                encodePartialBlit(cb, layer, t, R);
                finish(cb);
                const auto trace = dm05Fixture::readTrace();
                const auto audit = auditRenderSlice(trace, t0, wantIova);
                const auto st = readStats();
                const bool capped = !trace.empty() && trace.back().meta.kind == uint32_t(DMTraceKind::limit);
                const bool descOk = optimized ? ((st.fragmentDescriptor[4] & A8XX_TEX_MEMOBJ_4_FLAG) != 0)
                                              : (fragmentDescriptorBase() == textureGpuAddress(layer));
                if (capped || audit.renderSubmits < 1 || audit.clearEvents != 0 || !audit.allMrtMatch || !descOk) {
                    fprintf(stderr, "dm119 [2A] FAIL opt=%d step=%d capped=%d submits=%u clears=%u mrtMatch=%d descOk=%d\n",
                            optimized, step, int(capped), audit.renderSubmits, audit.clearEvents,
                            int(audit.allMrtMatch), int(descOk));
                    ok = false;
                }
            }
            ok &= checkSurfaceRegions(surfA, kBgA, R, kGreen1, optimized ? "2A-ubwc-surfA" : "2A-linear-surfA");
            ok &= checkSurfaceRegions(surfB, kBgB, R, kGreen1, optimized ? "2A-ubwc-surfB" : "2A-linear-surfB");
            // Reset R to black before next pass so UBWC pass checks real update.
            fillSurface(surfA, kBgA, R, kBlack);
            fillSurface(surfB, kBgB, R, kBlack);
        }
    }

    CFRelease(surfA);
    CFRelease(surfB);
    printf("dm119 [2A] inplace-texture-updates: %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

bool subtest2B_pendingWriteAliasDischarge(id<MTLDevice> device, id<MTLLibrary> shaders)
{
    // Candidate 2 (fad30420c): Draw 0 writes to import 1 (2 pages) and Draw 1 in the SAME
    // loadAction=Load render pass reads from import 2 (1 page overlapping import 1's first page).
    // Verify the child Draw IB emits CCU_CLEAN_COLOR + CACHE_CLEAN + CACHE_INVALIDATE7 + WFI.
    constexpr unsigned W = 64, H = 64;
    constexpr Rect R{8, 8, 32, 32};
    IOSurfaceRef surfA = makeBgraSurface(W, H, W * 4);
    fillSurface(surfA, kBgA, R, kBlack);

    bool ok = true;
    NSString* src = @R"msl(
        #include <metal_stdlib>
        using namespace metal;
        struct Vertex { float4 position [[attribute(0)]]; float2 uv [[attribute(3)]]; };
        struct Varying { float4 position [[position]]; float2 uv [[user(uv)]]; };
        vertex Varying rd_vs(Vertex in [[stage_in]]) { return {in.position, in.uv}; }
        fragment float4 rd_fs(Varying in [[stage_in]], device const float* src [[buffer(4)]]) {
            return float4(src[0], in.uv.x, in.uv.y, 1.0f);
        }
    )msl";
    NSError* error = nil;
    auto readLib = [device newLibraryWithSource:src options:nil error:&error];
    require(readLib != nil, error.localizedDescription.UTF8String ?: "dm119 2B compile reader");

    auto makePipe = [&](id<MTLFunction> vs, id<MTLFunction> fs) {
        auto* d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = vs;
        d.fragmentFunction = fs;
        d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        auto* v = [MTLVertexDescriptor new];
        v.attributes[0].format = MTLVertexFormatFloat4;
        v.attributes[3].format = MTLVertexFormatFloat2;
        v.attributes[3].offset = 16;
        v.layouts[0].stride = sizeof(Vertex);
        d.vertexDescriptor = v;
        NSError* err = nil;
        auto p = [device newRenderPipelineStateWithDescriptor:d error:&err];
        require(p != nil, err.localizedDescription.UTF8String ?: "dm119 2B render pipeline");
        return p;
    };

    auto writePipe = makePipe([shaders newFunctionWithName:@"mesh_vs"], [shaders newFunctionWithName:@"store_fs"]);
    auto readPipe = makePipe([readLib newFunctionWithName:@"rd_vs"], [readLib newFunctionWithName:@"rd_fs"]);

    const size_t twoPages = 2 * vm_page_size;
    void* mem = mmap(nullptr, twoPages, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    require(mem != MAP_FAILED, "dm119 2B mmap");
    std::memset(mem, 0, twoPages);

    @autoreleasepool {
        auto bufWrite = [device newBufferWithBytesNoCopy:mem length:twoPages options:shared deallocator:nil];
        auto bufRead = [device newBufferWithBytesNoCopy:mem length:vm_page_size options:shared deallocator:nil];
        auto texA = importBgra(device, surfA, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        require(bufWrite && bufRead && texA && bufWrite.gpuAddress != bufRead.gpuAddress,
                "dm119 2B distinct overlapping host imports");

        auto queue = [device newCommandQueue];
        auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
        const size_t t0 = dm05Fixture::readTrace().size();
        auto cb = [queue commandBuffer];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texA;
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        [enc setViewport:MTLViewport{0, 0, double(W), double(H), 0, 1}];
        [enc setScissorRect:MTLScissorRect{R.x, R.y, R.w, R.h}];
        [enc setVertexBuffer:vertex offset:0 atIndex:0];
        [enc setRenderPipelineState:writePipe];
        [enc setFragmentBuffer:bufWrite offset:0 atIndex:4];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setRenderPipelineState:readPipe];
        [enc setFragmentBuffer:bufRead offset:0 atIndex:4];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cb);

        const auto trace = dm05Fixture::readTrace();
        const auto audit = auditRenderSlice(trace, t0, textureGpuAddress(texA));
        if (audit.clearEvents != 0 || !audit.allMrtMatch || audit.drawsSeen != 2 ||
            audit.drawCcuBeforeLastDraw == 0 || audit.drawWfiBeforeLastDraw == 0 ||
            audit.drawCacheClean == 0 || audit.drawCacheInv == 0) {
            fprintf(stderr, "dm119 [2B] FAIL: missing pending-write alias discharge before draw1 draws=%u ccu=%u(pre=%u) clean=%u inv=%u wfi=%u(pre=%u) clears=%u submits=%u trace=%zu->%zu lastKind=%u lastFlags=0x%x\n",
                    audit.drawsSeen, audit.drawCcuClean, audit.drawCcuBeforeLastDraw,
                    audit.drawCacheClean, audit.drawCacheInv, audit.drawWfi, audit.drawWfiBeforeLastDraw,
                    audit.clearEvents, audit.renderSubmits, t0, trace.size(),
                    trace.empty() ? 0u : trace.back().meta.kind,
                    trace.empty() ? 0u : trace.back().payload.flags);
            ok = false;
        }
    }

    munmap(mem, twoPages);
    CFRelease(surfA);
    printf("dm119 [2B] pending-write-alias-discharge: %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

bool subtest3_splitPassAndDamage(id<MTLDevice> device, id<MTLLibrary> shaders)
{
    // Candidate 3: >128 draws in one loadAction=Load pass on swap A triggers split_pass
    // across multiple chunks (like WindowServer's OSK pass=146). Every chunk must keep
    // load=Load (zero clears), target A's real IOVA, and drop zero draws.
    constexpr unsigned W = 256, H = 128;
    constexpr Rect R{16, 16, 48, 32};
    constexpr unsigned kDraws = 140;
    IOSurfaceRef surfA = makeBgraSurface(W, H, W * 4);
    IOSurfaceRef surfB = makeBgraSurface(W, H, W * 4);
    fillSurface(surfA, kBgA, R, kGreen1);
    fillSurface(surfB, kBgB, R, kGreen2);

    bool ok = true;
    auto queue = [device newCommandQueue];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto pipe = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    auto flatPipe = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    auto* iconDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                        width:16 height:16 mipmapped:NO];
    iconDesc.storageMode = MTLStorageModeShared;
    iconDesc.usage = MTLTextureUsageShaderRead;
    iconDesc.allowGPUOptimizedContents = NO;
    auto dummyIcon = [device newTextureWithDescriptor:iconDesc];
    const std::array<float, 4> tint{1.f, 1.f, 1.f, 1.f};
    auto tintBuf = [device newBufferWithBytes:tint.data() length:sizeof(tint) options:shared];
    // Distinct per-draw uniform buffers push chunk.accesses over manifest_capacity (128),
    // exercising the same split_pass path as WindowServer's 112-draw OSK pass.
    NSMutableArray<id<MTLBuffer>>* drawUniforms = [NSMutableArray arrayWithCapacity:kDraws];
    for (unsigned i = 0; i < kDraws; ++i) {
        const std::array<float, 4> shift{float(i % 4) * 0.001f, 0.f, 0.f, 0.f};
        [drawUniforms addObject:[device newBufferWithBytes:shift.data() length:sizeof(shift) options:shared]];
    }

    @autoreleasepool {
        auto texA = importBgra(device, surfA, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        auto texB = importBgra(device, surfB, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        const uint64_t iovaA = textureGpuAddress(texA);

        const auto before = readStats();
        const size_t t0 = dm05Fixture::readTrace().size();
        auto cb = [queue commandBuffer];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texA;
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:pipe];
        [enc setViewport:MTLViewport{0, 0, double(W), double(H), 0, 1}];
        [enc setVertexBuffer:vertex offset:0 atIndex:0];
        [enc setFragmentTexture:dummyIcon atIndex:0];
        [enc setFragmentSamplerState:sampler atIndex:0];
        [enc setFragmentBuffer:tintBuf offset:0 atIndex:4];
        for (unsigned i = 0; i < kDraws; ++i) {
            [enc setVertexBuffer:drawUniforms[i] offset:0 atIndex:1];
            [enc setScissorRect:MTLScissorRect{R.x + (i % 8), R.y, R.w - (i % 8), R.h}];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding];
        finish(cb);

        const auto after = readStats();
        const auto trace = dm05Fixture::readTrace();
        const auto audit = auditRenderSlice(trace, t0, iovaA);
        if (audit.renderSubmits < 2 || audit.clearEvents != 0 || !audit.allMrtMatch ||
            after.draws != before.draws + kDraws) {
            fprintf(stderr, "dm119 [3] FAIL: split_pass submits=%u clears=%u mrtMatch=%d draws=%u/%u trace=%zu->%zu lastKind=%u\n",
                    audit.renderSubmits, audit.clearEvents, int(audit.allMrtMatch),
                    after.draws - before.draws, kDraws, t0, trace.size(),
                    trace.empty() ? 0u : trace.back().meta.kind);
            ok = false;
        }

        // Empty pass on B followed by scissored draw on B and A must not drop damage or clobber pixels.
        auto cbEmpty = [queue commandBuffer];
        auto* emptyPass = [MTLRenderPassDescriptor renderPassDescriptor];
        emptyPass.colorAttachments[0].texture = texB;
        emptyPass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        emptyPass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto e0 = [cbEmpty renderCommandEncoderWithDescriptor:emptyPass];
        [e0 endEncoding];
        finish(cbEmpty);

        const auto beforeAfterEmpty = readStats();
        auto cbAfter = [queue commandBuffer];
        auto* drawPass = [MTLRenderPassDescriptor renderPassDescriptor];
        drawPass.colorAttachments[0].texture = texB;
        drawPass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        drawPass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto e1 = [cbAfter renderCommandEncoderWithDescriptor:drawPass];
        [e1 setRenderPipelineState:flatPipe];
        [e1 setViewport:MTLViewport{0, 0, double(W), double(H), 0, 1}];
        [e1 setScissorRect:MTLScissorRect{R.x, R.y, R.w, R.h}];
        [e1 setVertexBuffer:vertex offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        finish(cbAfter);
        if (readStats().draws != beforeAfterEmpty.draws + 1) {
            fprintf(stderr, "dm119 [3] FAIL: draw after empty load=Load pass was dropped\n");
            ok = false;
        }
        ok &= checkSurfaceRegions(surfA, kBgA, R, kGreen1, "3-surfA-intact");
        ok &= checkSurfaceRegions(surfB, kBgB, R, kGreen2, "3-surfB-intact");
    }

    CFRelease(surfA);
    CFRelease(surfB);
    printf("dm119 [3] split-pass-and-damage: %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

} // namespace dm119Fixture

static void dm119(id<MTLDevice> device, char** argv)
{
    using namespace dm119Fixture;
    auto shaders = library(device, argv[2]);
    unsigned failures = 0;
    auto run = [&](const char* name, bool result) {
        (void)name;
        failures += !result;
    };
    // Run PM4-trace-auditing subtests before the pixel-only subtests so dmTrace stays well below its 16384-record cap.
    run("1A", subtest1A_swapLoadRotate(device, shaders));
    run("2B", subtest2B_pendingWriteAliasDischarge(device, shaders));
    run("3", subtest3_splitPassAndDamage(device, shaders));
    run("2A", subtest2A_inplaceTextureUpdates(device, shaders));
    run("1B", subtest1B_stagedEdgeLoad(device, shaders));
    run("1C", subtest1C_repackedWritableShadow(device, shaders));
    run("1D", subtest1D_heapSwapLifetime(device));
    printf("dm-119-partial-redraw-swap: failures=%u/7\n", failures);
    require(failures == 0, "dm119 partial-redraw swap test failed (see subtest lines above)");
}
