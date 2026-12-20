/* SPDX-License-Identifier: MIT */
// dm-37: Narrowed FBF wait-set verification through the real Metal API and
// Pure NativeAdrenoMetal bundle (SYSMEM Load/Clear/5-draw CA sequence + GMEM
// depth pass + live PM4 IB packet audit + S42 descriptor visibility +
// piano_render_fbf_sync_stats always-on counter verification).

namespace dm37Fixture {

struct Vertex {
    float position[4];
    float uv[2];
};

constexpr std::array<Vertex, 4> kFullQuad{{
    {{-1.f, -1.f, .25f, 1.f}, {0.f, 1.f}},
    {{ 1.f, -1.f, .25f, 1.f}, {1.f, 1.f}},
    {{-1.f,  1.f, .25f, 1.f}, {0.f, 0.f}},
    {{ 1.f,  1.f, .25f, 1.f}, {1.f, 0.f}},
}};

struct IbAudit {
    unsigned primary_ibs = 0, draw_ibs = 0;
    unsigned primary_inv_before_ib = 0;
    unsigned ccu_clean_color = 0, ccu_clean_depth = 0, cache_clean = 0;
    unsigned cache_inv = 0, resolve_clean = 0;
    unsigned wait_mem_writes = 0, wfi = 0, wait_for_me = 0;
    unsigned input_loads = 0, texmem_writes = 0;
};

void auditDrawIb(std::span<const uint32_t> words, IbAudit& out)
{
    ++out.draw_ibs;
    for (size_t i = 0; i < words.size();) {
        const uint32_t hdr = words[i];
        if (pkt_is_type4(hdr)) {
            const uint32_t reg = type4_pkt_offset(hdr);
            const uint32_t cnt = type4_pkt_size(hdr);
            require(i + 1 + cnt <= words.size(), "dm37 truncated type4 packet");
            if (reg <= REG_A6XX_SP_PS_TEXMEMOBJ_BASE &&
                REG_A6XX_SP_PS_TEXMEMOBJ_BASE < reg + cnt) {
                const uint32_t off = REG_A6XX_SP_PS_TEXMEMOBJ_BASE - reg;
                require(off + 1 < cnt, "dm37 SP_PS_TEXMEMOBJ_BASE lo+hi must be contiguous (S42 guard)");
                const uint64_t addr = uint64_t(words[i + 1 + off + 1]) << 32 | words[i + 1 + off];
                // 0 = the explicit null base of a draw without input attachments (d54254139: no inherited
                // base into a freed transient upload BO); every real descriptor base stays a 48-bit heap IOVA.
                if (addr != 0) {
                    require((addr % 64) == 0 && (addr >> 32) != 0,
                            "dm37 SP_PS_TEXMEMOBJ_BASE keeps 64B-aligned 48-bit heap IOVA");
                    ++out.texmem_writes;
                }
            }
            i += 1 + cnt;
        } else if (pkt_is_type7(hdr)) {
            const uint32_t opc = cp_type7_opcode(hdr);
            const uint32_t cnt = type7_pkt_size(hdr);
            require(i + 1 + cnt <= words.size(), "dm37 truncated type7 packet");
            if (opc == CP_EVENT_WRITE7 && cnt >= 1) {
                const uint32_t ev = words[i + 1] & 0xff;
                out.ccu_clean_color += ev == CCU_CLEAN_COLOR;
                out.ccu_clean_depth += ev == CCU_CLEAN_DEPTH;
                out.cache_clean += ev == CACHE_CLEAN;
                out.cache_inv += ev == CACHE_INVALIDATE7;
                out.resolve_clean += ev == CCU_RESOLVE_CLEAN;
            } else if (opc == CP_WAIT_MEM_WRITES) {
                ++out.wait_mem_writes;
            } else if (opc == CP_WAIT_FOR_IDLE) {
                ++out.wfi;
            } else if (opc == CP_WAIT_FOR_ME) {
                ++out.wait_for_me;
            } else if (opc == CP_LOAD_STATE6_FRAG && cnt == 3) {
                constexpr uint32_t ctrl = CP_LOAD_STATE6_0_STATE_TYPE(ST6_CONSTANTS) |
                                          CP_LOAD_STATE6_0_STATE_SRC(SS6_INDIRECT) |
                                          CP_LOAD_STATE6_0_STATE_BLOCK(SB6_FS_TEX);
                if ((words[i + 1] & ~CP_LOAD_STATE6_0_NUM_UNIT__MASK) == ctrl) {
                    const uint64_t addr = uint64_t(words[i + 3]) << 32 | words[i + 2];
                    require((addr % 64) == 0 && (addr >> 32) != 0,
                            "dm37 CP_LOAD_STATE6_FRAG keeps 64B-aligned 48-bit heap IOVA");
                    ++out.input_loads;
                }
            }
            i += 1 + cnt;
        } else {
            require(false, "dm37 invalid PM4 packet header in draw IB");
        }
    }
}

void auditPrimaryIb(std::span<const uint32_t> words, IbAudit& out)
{
    ++out.primary_ibs;
    bool saw_inv = false, saw_wfi_after_inv = false, saw_ib = false;
    for (size_t i = 0; i < words.size();) {
        const uint32_t hdr = words[i];
        if (pkt_is_type4(hdr)) {
            const uint32_t cnt = type4_pkt_size(hdr);
            require(i + 1 + cnt <= words.size(), "dm37 truncated type4 packet in primary IB");
            i += 1 + cnt;
        } else if (pkt_is_type7(hdr)) {
            const uint32_t opc = cp_type7_opcode(hdr);
            const uint32_t cnt = type7_pkt_size(hdr);
            require(i + 1 + cnt <= words.size(), "dm37 truncated type7 packet in primary IB");
            if (!saw_ib) {
                if (opc == CP_EVENT_WRITE7 && cnt >= 1 && (words[i + 1] & 0xff) == CACHE_INVALIDATE7)
                    saw_inv = true;
                else if (opc == CP_WAIT_FOR_IDLE && saw_inv)
                    saw_wfi_after_inv = true;
                else if (opc == CP_INDIRECT_BUFFER) {
                    saw_ib = true;
                    if (saw_wfi_after_inv)
                        ++out.primary_inv_before_ib;
                }
            }
            i += 1 + cnt;
        } else {
            require(false, "dm37 invalid PM4 packet header in primary IB");
        }
    }
}

IbAudit auditTraceSince(size_t start_index)
{
    IbAudit out{};
    const auto records = dm05Fixture::readTrace();
    for (size_t idx = start_index; idx < records.size(); ++idx) {
        const auto& rec = records[idx];
        if (rec.meta.kind != uint32_t(DMTraceKind::ib))
            continue;
        require((rec.data.size() & 3) == 0, "dm37 non-dword IB body");
        std::vector<uint32_t> words(rec.data.size() / 4);
        if (!rec.data.empty())
            std::memcpy(words.data(), rec.data.data(), rec.data.size());
        const bool isPrimary = rec.payload.parent == 0 ||
            (rec.payload.parent <= records.size() &&
             records[rec.payload.parent - 1].meta.kind == uint32_t(DMTraceKind::attempt));
        if (isPrimary)
            auditPrimaryIb(words, out);
        else
            auditDrawIb(words, out);
    }
    return out;
}

size_t traceEndIndex()
{
    return dm05Fixture::readTrace().size();
}

id<MTLRenderPipelineState> makePipeline(id<MTLDevice> device, id<MTLLibrary> lib,
                                        NSString* fsName, MTLPixelFormat depthFmt = MTLPixelFormatInvalid)
{
    auto* desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [lib newFunctionWithName:@"quad_vs"];
    desc.fragmentFunction = [lib newFunctionWithName:fsName];
    require(desc.vertexFunction && desc.fragmentFunction, "dm37 load CA FBF shader functions");
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    desc.colorAttachments[0].blendingEnabled = NO;
    desc.depthAttachmentPixelFormat = depthFmt;
    auto* vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat4;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[3].format = MTLVertexFormatFloat2;
    vd.attributes[3].offset = 16;
    vd.attributes[3].bufferIndex = 0;
    vd.layouts[0].stride = sizeof(Vertex);
    desc.vertexDescriptor = vd;
    NSError* error = nil;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    require(pso != nil, error ? error.localizedDescription.UTF8String : "dm37 pipeline creation failed");
    return pso;
}

} // namespace dm37Fixture

static void dm37(id<MTLDevice> device, char** argv)
{
    using namespace dm37Fixture;
    // Capability stays YES (rows a-g depend on it).
    SEL fbfSel = sel_registerName("isFramebufferReadSupported");
    require([(id)device respondsToSelector:fbfSel] &&
                ((BOOL (*)(id, SEL))objc_msgSend)(device, fbfSel) == YES,
            "dm37 device must keep isFramebufferReadSupported=YES");

    const auto readFbfStats = symbol<void (*)(struct piano_render_fbf_sync_stats*)>("piano_render_fbf_sync_stats");
    require(readFbfStats != nullptr, "dm37 piano_render_fbf_sync_stats symbol exported");

    id<MTLLibrary> lib = library(device, argv[2]);
    id<MTLCommandQueue> queue = [device newCommandQueue];
    require(lib && queue, "dm37 metallib and command queue");

    auto pSolid = makePipeline(device, lib, @"ca_solid_fs");
    auto pMask = makePipeline(device, lib, @"ca_shape_mask_fbf_fs");
    auto pGen = makePipeline(device, lib, @"ca_generic_blend_fbf_fs");
    auto pSolidZ = makePipeline(device, lib, @"ca_solid_fs", MTLPixelFormatDepth32Float);
    auto pMaskZ = makePipeline(device, lib, @"ca_shape_mask_fbf_fs", MTLPixelFormatDepth32Float);
    auto pGenZ = makePipeline(device, lib, @"ca_generic_blend_fbf_fs", MTLPixelFormatDepth32Float);

    id<MTLBuffer> vbuf = [device newBufferWithBytes:kFullQuad.data() length:sizeof(kFullQuad)
                                            options:MTLResourceStorageModeShared];
    const std::array<float, 4> zero4{0, 0, 0, 0};
    const std::array<float, 4> yellow{0.9f, 0.8f, 0.2f, 1.0f};
    const std::array<float, 4> outside{0.1f, 0.2f, 0.3f, 1.0f};
    const std::array<float, 4> redHalf{1.0f, 0.0f, 0.0f, 0.5f};
    const std::array<float, 4> green{0.0f, 0.8f, 0.4f, 1.0f};
    const std::array<float, 4> blueHalf{0.0f, 0.0f, 1.0f, 0.5f};

    constexpr NSUInteger W = 256, H = 128;
    auto* colorDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                         width:W height:H mipmapped:NO];
    colorDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    colorDesc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> colorTex = [device newTextureWithDescriptor:colorDesc];

    auto* depthDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                         width:W height:H mipmapped:NO];
    depthDesc.usage = MTLTextureUsageRenderTarget;
    depthDesc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> depthTex = [device newTextureWithDescriptor:depthDesc];
    require(colorTex && depthTex, "dm37 render target textures");

    auto emitDraw = [&](id<MTLRenderCommandEncoder> enc, id<MTLRenderPipelineState> pso,
                        const std::array<float, 4>& c,
                        NSUInteger x, NSUInteger y, NSUInteger w, NSUInteger h) {
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vbuf offset:0 atIndex:0];
        [enc setVertexBytes:zero4.data() length:sizeof(zero4) atIndex:1];
        [enc setFragmentBytes:c.data() length:sizeof(c) atIndex:4];
        [enc setViewport:{double(x), double(y), double(w), double(h), 0.0, 1.0}];
        [enc setScissorRect:{x, y, w, h}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    };

    // Pass 1: SYSMEM load=Load single FBF draw -> elided (0 draw-IB sync packets),
    // chunk-entry CACHE_INVALIDATE7 + WFI in primary IB protects descriptor visibility.
    struct piano_render_fbf_sync_stats s0{}, s1{};
    readFbfStats(&s0);
    size_t t0 = traceEndIndex();
    {
        auto* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = colorTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        emitDraw(enc, pMask, outside, 0, 0, W, H);
        [enc endEncoding];
        finish(cb);
    }
    readFbfStats(&s1);
    const auto a1 = auditTraceSince(t0);
    require(s1.fbf_draws - s0.fbf_draws == 1 && s1.elided - s0.elided == 1 &&
                s1.full_wait_sets == s0.full_wait_sets && s1.sysmem_flushes == s0.sysmem_flushes,
            "dm37 Pass 1 (SYSMEM Load) elides FBF sync with 0 full wait sets");
    require(a1.primary_inv_before_ib == 1 && a1.draw_ibs == 1 && a1.ccu_clean_color == 0 &&
                a1.ccu_clean_depth == 0 && a1.cache_clean == 0 && a1.cache_inv == 0 &&
                a1.resolve_clean == 0 && a1.wait_mem_writes == 0 && a1.wait_for_me == 0 &&
                a1.input_loads == 1 && a1.texmem_writes == 1,
            "dm37 Pass 1 PM4 pins 0 prefix sync events, chunk-entry UCHE invalidate, and non-torn 48-bit descriptor");

    // Pass 2: SYSMEM load=Clear single FBF draw -> 2-pkt UcheInvalidate only.
    s0 = s1;
    t0 = traceEndIndex();
    {
        auto* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = colorTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        emitDraw(enc, pMask, outside, 0, 0, W, H);
        [enc endEncoding];
        finish(cb);
    }
    readFbfStats(&s1);
    const auto a2 = auditTraceSince(t0);
    require(s1.fbf_draws - s0.fbf_draws == 1 && s1.clear_invalidates - s0.clear_invalidates == 1 &&
                s1.full_wait_sets == s0.full_wait_sets && s1.sysmem_flushes == s0.sysmem_flushes,
            "dm37 Pass 2 (SYSMEM Clear) emits clear_invalidate=1, full_wait_sets=0");
    require(a2.ccu_clean_color == 0 && a2.ccu_clean_depth == 0 && a2.cache_clean == 0 &&
                a2.cache_inv == 1 && a2.resolve_clean == 0 && a2.wait_mem_writes == 0 &&
                a2.wait_for_me == 0,
            "dm37 Pass 2 PM4 pins 2-pkt CACHE_INVALIDATE7+WFI with 0 CCU cleans");

    // Pass 3: Real 5-draw CA SYSMEM sequence (solid -> overlapping mask -> disjoint generic
    // -> overlapping solid -> overlapping generic).
    s0 = s1;
    t0 = traceEndIndex();
    {
        auto* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = colorTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        emitDraw(enc, pSolid, yellow,   0,   0, W,   H);
        emitDraw(enc, pMask,  outside,  0,   0, 128, H);
        emitDraw(enc, pGen,   redHalf,  192, 0, 64,  H);
        emitDraw(enc, pSolid, green,    0,   0, 128, 64);
        emitDraw(enc, pGen,   blueHalf, 0,   0, 128, 64);
        [enc endEncoding];
        finish(cb);
    }
    readFbfStats(&s1);
    const auto a3 = auditTraceSince(t0);
    require(s1.fbf_draws - s0.fbf_draws == 3 && s1.sysmem_flushes - s0.sysmem_flushes == 2 &&
                s1.elided - s0.elided == 1 && s1.full_wait_sets == s0.full_wait_sets,
            "dm37 Pass 3 (CA 5-draw SYSMEM) flushes 2 overlapping FBF draws and elides 1 disjoint");
    require(a3.ccu_clean_color == 2 && a3.ccu_clean_depth == 0 && a3.cache_clean == 0 &&
                a3.cache_inv == 2 && a3.resolve_clean == 0 && a3.wait_mem_writes == 0 &&
                a3.wait_for_me == 0 && a3.input_loads == 3,
            "dm37 Pass 3 PM4 pins exact 3-pkt SysmemColorFetch x2, 0 forbidden packets");

    // Pass 4: GMEM pass (uncompressed Depth32Float + 4 draws F->F->N->F):
    // 0 CCU cleans in draw IB, 2 UcheInvalidates (d0 tile-load + d3 after NO_FLUSH d2), 1 elided (d1).
    s0 = s1;
    t0 = traceEndIndex();
    const auto hostBefore = readStats();
    {
        auto* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = colorTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = depthTex;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        emitDraw(enc, pMaskZ,  outside, 0, 0, W, H);
        emitDraw(enc, pGenZ,   redHalf, 0, 0, W, H);
        emitDraw(enc, pSolidZ, green,   0, 0, W, H);
        emitDraw(enc, pGenZ,   blueHalf, 0, 0, W, H);
        [enc endEncoding];
        finish(cb);
    }
    readFbfStats(&s1);
    const auto hostAfter = readStats();
    const auto a4 = auditTraceSince(t0);
    require(hostAfter.tiles > hostBefore.tiles, "dm37 Pass 4 selected GMEM tile mode");
    require(s1.fbf_draws - s0.fbf_draws == 3 && s1.gmem_invalidates - s0.gmem_invalidates == 2 &&
                s1.elided - s0.elided == 1 && s1.sysmem_flushes == s0.sysmem_flushes &&
                s1.full_wait_sets == s0.full_wait_sets,
            "dm37 Pass 4 (GMEM F->F->N->F) emits 0 CCU cleans, 2 gmem_invalidates, 1 elided, 0 full wait sets");
    require(a4.ccu_clean_color == 0 && a4.ccu_clean_depth == 0 && a4.cache_clean == 0 &&
                a4.cache_inv == 2 && a4.resolve_clean == 0 && a4.wait_mem_writes == 0 &&
                a4.wait_for_me == 0 && a4.input_loads == 3,
            "dm37 Pass 4 PM4 pins 0 CCU cleans in GMEM and 0 forbidden packets");

    printf("dm37-fbf-waitset: fbf_draws=%llu full_wait_sets=%llu sysmem_flushes=%llu "
           "clear_invalidates=%llu gmem_invalidates=%llu elided=%llu gmem_tiles=%u\n",
           (unsigned long long)s1.fbf_draws, (unsigned long long)s1.full_wait_sets,
           (unsigned long long)s1.sysmem_flushes, (unsigned long long)s1.clear_invalidates,
           (unsigned long long)s1.gmem_invalidates, (unsigned long long)s1.elided,
           hostAfter.tiles - hostBefore.tiles);
}
