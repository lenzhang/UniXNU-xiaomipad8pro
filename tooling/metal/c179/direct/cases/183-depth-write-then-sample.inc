/* SPDX-License-Identifier: MIT */
// dm-183 (D10): a depth clear pass, then a colour pass whose fragment stage samples that depth texture, in one
// command buffer (Dawn DepthSamplingTest.SampleDepthOnly) and, as the control, in two. The draw must sample the
// cleared surface; the clear drains its blit cache in an earlier primary IB (CCU_RESOLVE_CLEAN + WFI, Mesa
// tu6_emit_flushes FD_CCU_CLEAN_BLIT_CACHE); the sampling pass's own IB cleans and invalidates the depth CCU and UCHE
// and waits for idle before it calls the draws (Mesa tu_emit_cache_flush_ccu, tu6_emit_flushes order). The one-job
// form carries the same IB words as the two-job form: on the host side the job boundary adds nothing the pass
// boundary lacks. Addresses in the IBs are compared as (buffer ordinal by first use in the run, byte offset in
// the buffer): the one command buffer shares its upload arena BO between the two passes, while the two command
// buffers each have their own arena BO at another address; every offset in the arena and every other word match.

namespace dm183Fixture {

// A raw command word (or the high word of an address pair, whose low bits are size flags and stay raw), or
// a buffer address in a BO the job's manifest names, normalised to its buffer's ordinal and byte offset.
struct Word {
    bool address = false;
    uint32_t raw = 0;
    uint64_t ordinal = 0, offset = 0;
    bool operator==(const Word&) const = default;
};
using CanonicalIb = std::vector<Word>;

struct Buffer {
    uint64_t base = 0, end = 0; // [base, end) of one manifest-named BO
};

struct Observed {
    uint64_t cleared = 0, sampled = 0;
    size_t clearIb = SIZE_MAX, drawIb = SIZE_MAX;
    bool clearDrained = false, headSynced = false;
    std::vector<CanonicalIb> ibs; // the IBs with timing stamps zeroed and buffer addresses normalised
};

Observed observe(size_t first)
{
    Observed out;
    const auto records = dm05Fixture::readTrace();
    const auto resolveBase = REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO + 1;
    std::vector<std::vector<uint32_t>> rawIbs;
    std::vector<Buffer> buffers;
    for (size_t r = first; r < records.size(); ++r) {
        const auto& record = records[r];
        if (record.meta.kind == uint32_t(DMTraceKind::manifest)) {
            // One manifest entry per BO the job touches: iova is the BO base plus meta.offset and length its
            // mapped bytes (offset zero, the whole BO), so the entry gives the buffer's extent.
            if (record.payload.iova >= record.meta.offset && record.meta.length) {
                const uint64_t base = record.payload.iova - record.meta.offset;
                const uint64_t end = base + record.meta.offset + record.meta.length;
                const auto found = std::ranges::find(buffers, base, &Buffer::base);
                if (found == buffers.end())
                    buffers.push_back({base, end});
                else
                    found->end = std::max(found->end, end);
            }
            continue;
        }
        if (record.meta.kind != uint32_t(DMTraceKind::ib))
            continue;
        require(record.payload.status == kIOReturnSuccess && !record.payload.flags && record.data.size() % 4 == 0,
                "dm183 IB capture is incomplete");
        std::vector<uint32_t> words(record.data.size() / 4);
        std::memcpy(words.data(), record.data.data(), record.data.size());
        auto kept = words;
        std::optional<uint32_t> baseLo, baseHi;
        bool resolving = false, cleanDepth = false, invalidateDepth = false, invalidateUche = false, idle = false;
        for (size_t i = 0; i < words.size();) {
            const auto at = i;
            const auto header = words[i++];
            const bool reg = pkt_is_type4(header);
            require(reg || pkt_is_type7(header), "dm183 invalid packet header");
            const auto count = reg ? type4_pkt_size(header) : type7_pkt_size(header);
            require(count <= words.size() - i, "dm183 truncated packet");
            if (reg) {
                for (uint32_t j = 0; j < count; ++j) {
                    if (type4_pkt_offset(header) + j == resolveBase)
                        baseLo = words[i + j];
                    if (type4_pkt_offset(header) + j == resolveBase + 1)
                        baseHi = words[i + j];
                }
                i += count;
                continue;
            }
            const auto opcode = cp_type7_opcode(header);
            const auto event = count ? words[i] & CP_EVENT_WRITE7_0_EVENT__MASK : 0u;
            const bool write7 = opcode == CP_EVENT_WRITE7;
            if (opcode == CP_REG_TO_MEM && count == 3)
                kept[at + 2] = kept[at + 3] = 0; // where the GPU timing stamp lands
            if (write7 && event == CCU_RESOLVE && baseLo && baseHi && !out.cleared) { // the first pass's clear
                out.cleared = uint64_t(*baseHi) << 32 | *baseLo;
                out.clearIb = rawIbs.size();
                resolving = true;
            }
            if (write7 && event == CCU_RESOLVE_CLEAN && resolving) {
                resolving = false;
                out.clearDrained = true;
            }
            if (write7 && event == CCU_CLEAN_DEPTH)
                cleanDepth = true;
            if (write7 && event == CCU_INVALIDATE_DEPTH && cleanDepth)
                invalidateDepth = true;
            if (write7 && event == CACHE_INVALIDATE7 && invalidateDepth)
                invalidateUche = true;
            if (opcode == CP_WAIT_FOR_IDLE && invalidateUche)
                idle = true;
            if (opcode == CP_INDIRECT_BUFFER && out.drawIb == SIZE_MAX && out.clearIb != SIZE_MAX &&
                out.clearIb < rawIbs.size()) {
                out.drawIb = rawIbs.size();
                out.headSynced = idle;
            }
            i += count;
        }
        rawIbs.push_back(std::move(kept));
    }
    // A 64-bit address operand is a (low, high) word pair whose high word's low 17 bits name the upper
    // address bits (CP_LOAD_STATE6 keeps its size in the other high bits). When the address lies inside a
    // manifest-named BO, both words become the buffer's ordinal (first use in the run's IBs) and the offset.
    std::vector<uint64_t> firstUse;
    for (const auto& words : rawIbs) {
        CanonicalIb ib;
        ib.reserve(words.size());
        for (size_t i = 0; i < words.size();) {
            bool paired = false;
            if (i + 1 < words.size() && (words[i + 1] & 0x1FFFF)) {
                const uint64_t address = uint64_t(words[i + 1] & 0x1FFFF) << 32 | words[i];
                for (const auto& buffer : buffers) {
                    if (address < buffer.base || address >= buffer.end)
                        continue;
                    const auto at = std::ranges::find(firstUse, buffer.base);
                    uint64_t ordinal = 0;
                    if (at == firstUse.end()) {
                        ordinal = firstUse.size();
                        firstUse.push_back(buffer.base);
                    } else {
                        ordinal = uint64_t(at - firstUse.begin());
                    }
                    ib.push_back({.address = true, .ordinal = ordinal, .offset = address - buffer.base});
                    ib.push_back({.raw = words[i + 1]});
                    i += 2;
                    paired = true;
                    break;
                }
            }
            if (!paired)
                ib.push_back({.raw = words[i++]});
        }
        out.ibs.push_back(std::move(ib));
    }
    return out;
}

// Negative-check hook: flip one bit of the first raw (not an address) word.
bool mutateNonAddress(std::vector<CanonicalIb>& ibs)
{
    for (auto& ib : ibs)
        for (auto& word : ib)
            if (!word.address && word.raw) {
                word.raw ^= 1u;
                return true;
            }
    return false;
}

} // namespace dm183Fixture

static void dm183(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto textured = renderPipeline(device, shaders, MTLPixelFormatRGBA8Unorm, false, false, true);
    auto queue = [device newCommandQueue];
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:1 height:1
                                                                mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> depth = [device newTextureWithDescriptor:desc];
    desc.pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLTexture> color = [device newTextureWithDescriptor:desc];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    const std::array<float, 4> offset{0, 0, 0, 0};
    auto recordKernel = symbol<decltype(&piano_phase3_host_record_kernel)>("piano_phase3_host_record_kernel");
    auto kernelDraws = symbol<decltype(&piano_phase3_host_kernel_draws)>("piano_phase3_host_kernel_draws");
    require(textured && queue && depth && color && vertex && sampler, "dm183 resources");

    const auto run = [&](bool split) {
        const auto before = readStats();
        const size_t first = dm05Fixture::readTrace().size();
        recordKernel(true);
        auto cb = [queue commandBuffer];
        auto* clear = [MTLRenderPassDescriptor renderPassDescriptor];
        clear.depthAttachment.texture = depth;
        clear.depthAttachment.loadAction = MTLLoadActionClear;
        clear.depthAttachment.storeAction = MTLStoreActionStore;
        clear.depthAttachment.clearDepth = .3;
        auto enc = [cb renderCommandEncoderWithDescriptor:clear];
        [enc endEncoding];
        if (split) {
            finish(cb);
            cb = [queue commandBuffer];
        }
        auto* sample = [MTLRenderPassDescriptor renderPassDescriptor];
        sample.colorAttachments[0].texture = color;
        sample.colorAttachments[0].loadAction = MTLLoadActionClear;
        sample.colorAttachments[0].storeAction = MTLStoreActionStore;
        enc = [cb renderCommandEncoderWithDescriptor:sample];
        [enc setRenderPipelineState:textured];
        [enc setVertexBuffer:vertex offset:0 atIndex:0];
        [enc setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
        [enc setFragmentTexture:depth atIndex:0];
        [enc setFragmentSamplerState:sampler atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cb);
        DirectHostKernelDraw draws[2]{};
        const size_t count = kernelDraws(draws, 2);
        recordKernel(false);
        auto observed = dm183Fixture::observe(first);
        const auto after = readStats();
        require(count == 1 && draws[0].sampledCount == 1, "dm183 one draw sampling one texture");
        observed.sampled = draws[0].sampled[0];
        require(after.renderJobs - before.renderJobs == (split ? 2u : 1u) && after.passes - before.passes == 2,
                "dm183 two passes in one job (one command buffer) or in two jobs (two)");
        require(observed.cleared && observed.sampled == observed.cleared,
                "dm183 the draw samples the depth surface the first pass cleared");
        require(observed.clearDrained && observed.drawIb != SIZE_MAX && observed.clearIb < observed.drawIb,
                "dm183 the clear drains its blit cache in an IB before the sampling pass");
        require(observed.headSynced,
                "dm183 the sampling pass cleans and invalidates the depth CCU and UCHE and waits before its draws");
        return observed;
    };
    const auto joined = run(false);
    const auto split = run(true);
    require(joined.ibs == split.ibs, "dm183 one job carries the same IB words as two");
    // The comparison still sees a real command-word difference: one raw word changed.
    auto changed = split.ibs;
    require(dm183Fixture::mutateNonAddress(changed) && !(joined.ibs == changed),
            "dm183 a changed non-address word still differs");
}
