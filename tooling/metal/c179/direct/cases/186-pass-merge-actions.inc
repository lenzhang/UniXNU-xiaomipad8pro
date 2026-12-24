/* SPDX-License-Identifier: MIT */
// dm-186: render-pass merge keeps every pass's store and resolve actions (Dawn
// MultisampledRenderingTest.ResolveOneMultisampledTextureTwice).
//
// On this device MTLGPUFamilyCommon2 is NO (DirectDevice.inc), so Dawn enables
// EmulateStoreAndMSAAResolve by default and encodes the test as four render encoders on one 4x MSAA
// target M: draw with Store, resolve pass into A (LOAD + MultisampleResolve), drawless pass with
// Load + Store, resolve pass into B (Load + MultisampleResolve). Merging the pass pair into A must
// both store M and resolve A (StoreAndMultisampleResolve), or the next pass loads an unstored M.
// The variants pin the table: same resolve target merges; another resolve target or a later Clear
// takes the boundary; depth resolves follow the same rule; store+resolve+resolve merge to one pass.

namespace dm186Fixture {

struct Event {
    uint64_t dest;
    bool store; // false: multisample resolve; true: backing store
};

// The CCU_RESOLVE store events in the trace since `start`: the RB resolve system buffer base
// (register 0x88d8/0x88d9) and whether the event is a multisample resolve (single-sample
// destination) or a backing store (sample count in the system buffer info).
std::vector<Event> eventsSince(size_t start)
{
    std::vector<Event> events;
    std::map<uint32_t, uint32_t> regs;
    const auto records = dm05Fixture::readTrace();
    for (size_t r = start; r < records.size(); ++r) {
        if (records[r].meta.kind != uint32_t(DMTraceKind::ib))
            continue;
        std::vector<uint32_t> words(records[r].data.size() / sizeof(uint32_t));
        if (!words.empty())
            std::memcpy(words.data(), records[r].data.data(), words.size() * sizeof(uint32_t));
        for (size_t i = 0; i < words.size();) {
            const bool registers = pkt_is_type4(words[i]);
            require(registers || pkt_is_type7(words[i]), "dm186 PM4 packet");
            const size_t count = registers ? type4_pkt_size(words[i]) : type7_pkt_size(words[i]);
            require(i + 1 + count <= words.size(), "dm186 truncated PM4 packet");
            if (registers) {
                for (size_t j = 0; j < count; ++j)
                    regs[type4_pkt_offset(words[i]) + uint32_t(j)] = words[i + 1 + j];
            } else if (cp_type7_opcode(words[i]) == CP_EVENT_WRITE7 && count >= 1 &&
                       (words[i + 1] & CP_EVENT_WRITE7_0_EVENT__MASK) ==
                           CP_EVENT_WRITE7_0_EVENT(CCU_RESOLVE)) {
                const uint32_t op = regs[REG_A6XX_RB_RESOLVE_OPERATION];
                const uint32_t gmem = regs[REG_A6XX_RB_RESOLVE_GMEM_BUFFER_INFO];
                const uint32_t sys = regs[REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO];
                if ((op & A6XX_RB_RESOLVE_OPERATION_TYPE__MASK) == A6XX_RB_RESOLVE_OPERATION_TYPE(BLIT_EVENT_STORE) &&
                    (gmem & A6XX_RB_RESOLVE_GMEM_BUFFER_INFO_SAMPLES__MASK)) {
                    const bool resolve = !(sys & A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO_SAMPLES__MASK);
                    events.push_back({uint64_t(regs[REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_BASE + 1]) << 32 |
                                      regs[REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_BASE], !resolve});
                }
            }
            i += 1 + count;
        }
    }
    return events;
}

unsigned count(const std::vector<Event>& events, uint64_t dest, bool store)
{
    return unsigned(std::ranges::count_if(events, [&](const Event& e) { return e.store == store && e.dest == dest; }));
}

uint64_t textureAddress(id<MTLTexture> texture)
{
    return ((uint64_t (*)(id, SEL))objc_msgSend)(texture, sel_registerName("gpuAddress"));
}

} // namespace dm186Fixture

static void dm186(id<MTLDevice> device, char** argv)
{
    using namespace dm186Fixture;
    auto shaders = library(device, argv[2]);
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatRGBA8Unorm, false, true, false);
    auto depthPipeline = renderPipeline(device, shaders, MTLPixelFormatRGBA8Unorm, true, true, false);
    auto queue = [device newCommandQueue];
    require(pipeline && depthPipeline && queue, "dm186 pipelines and queue");
    const auto texture = [&](MTLPixelFormat format, NSUInteger samples) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:3 height:3 mipmapped:NO];
        desc.textureType = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
        desc.sampleCount = samples;
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> result = [device newTextureWithDescriptor:desc];
        require(result != nil, "dm186 texture");
        return result;
    };
    auto color = texture(MTLPixelFormatRGBA8Unorm, 4);
    auto a = texture(MTLPixelFormatRGBA8Unorm, 1), b = texture(MTLPixelFormatRGBA8Unorm, 1);
    auto depth = texture(MTLPixelFormatDepth32Float, 4);
    auto da = texture(MTLPixelFormatDepth32Float, 1), db = texture(MTLPixelFormatDepth32Float, 1);
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    require(color && a && b && depth && da && db && vertex, "dm186 resources");
    const uint64_t mAddr = textureAddress(color), aAddr = textureAddress(a), bAddr = textureAddress(b);
    const uint64_t dAddr = textureAddress(depth), daAddr = textureAddress(da), dbAddr = textureAddress(db);
    require(mAddr != aAddr && aAddr != bAddr && daAddr != dbAddr, "dm186 distinct addresses");

    const auto draw = [&](id<MTLRenderCommandEncoder> encoder, id<MTLRenderPipelineState> state, unsigned count) {
        if (!count)
            return;
        [encoder setRenderPipelineState:state];
        [encoder setVertexBuffer:vertex offset:0 atIndex:0];
        for (unsigned i = 0; i < count; ++i)
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    };
    const auto colorPass = [&](id<MTLCommandBuffer> cb, MTLLoadAction load, MTLStoreAction store,
                               id<MTLTexture> resolve, unsigned draws) {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = color;
        pass.colorAttachments[0].loadAction = load;
        pass.colorAttachments[0].storeAction = store;
        if (resolve)
            pass.colorAttachments[0].resolveTexture = resolve;
        auto encoder = [cb renderCommandEncoderWithDescriptor:pass];
        require(encoder != nil, "dm186 color encoder");
        draw(encoder, pipeline, draws);
        [encoder endEncoding];
    };
    const auto depthPass = [&](id<MTLCommandBuffer> cb, MTLLoadAction colorLoad, MTLLoadAction depthLoad,
                               id<MTLTexture> depthResolve, unsigned draws) {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = color;
        pass.colorAttachments[0].loadAction = colorLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.depthAttachment.texture = depth;
        pass.depthAttachment.loadAction = depthLoad;
        pass.depthAttachment.storeAction = MTLStoreActionStoreAndMultisampleResolve;
        pass.depthAttachment.resolveTexture = depthResolve;
        auto encoder = [cb renderCommandEncoderWithDescriptor:pass];
        require(encoder != nil, "dm186 depth encoder");
        draw(encoder, depthPipeline, draws);
        [encoder endEncoding];
    };

    // 1. Dawn's four encoders (emulated StoreAndMultisampleResolve): the merged store pass keeps
    //    the backing store and adds the resolve; the next store pass is its own GPU pass.
    {
        const auto before = readStats();
        const auto traceStart = dm05Fixture::readTrace().size();
        auto cb = [queue commandBuffer];
        colorPass(cb, MTLLoadActionClear, MTLStoreActionStore, nil, 1);
        colorPass(cb, MTLLoadActionLoad, MTLStoreActionMultisampleResolve, a, 0);
        colorPass(cb, MTLLoadActionLoad, MTLStoreActionStore, nil, 0);
        colorPass(cb, MTLLoadActionLoad, MTLStoreActionMultisampleResolve, b, 0);
        finish(cb);
        const auto after = readStats();
        const auto events = eventsSince(traceStart);
        require(after.renders - before.renders == 2 && after.resolves - before.resolves == 2 &&
                count(events, aAddr, false) == 1 && count(events, bAddr, false) == 1 &&
                count(events, mAddr, true) == 2 &&
                events.size() == 4, "dm186 Dawn emulated sequence stores M and resolves A and B");
        printf("dm-186 Dawn emulated 4-encoder: 2 passes, resolve A + B, store M twice\n");
    }
    // 2. The direct Metal shape: pass 1 resolves A, pass 2 resolves B; different targets keep both
    //    resolves (2 passes), the same target twice merges into one pass with one resolve.
    {
        const auto before = readStats();
        const auto traceStart = dm05Fixture::readTrace().size();
        auto cb = [queue commandBuffer];
        colorPass(cb, MTLLoadActionClear, MTLStoreActionStoreAndMultisampleResolve, a, 2);
        colorPass(cb, MTLLoadActionLoad, MTLStoreActionStoreAndMultisampleResolve, b, 0);
        finish(cb);
        const auto after = readStats();
        const auto events = eventsSince(traceStart);
        require(after.renders - before.renders == 2 && count(events, aAddr, false) == 1 &&
                count(events, bAddr, false) == 1 && count(events, mAddr, true) == 2 &&
                events.size() == 4, "dm186 different resolve targets keep two passes and both resolves");
    }
    {
        const auto before = readStats();
        const auto traceStart = dm05Fixture::readTrace().size();
        auto cb = [queue commandBuffer];
        colorPass(cb, MTLLoadActionClear, MTLStoreActionStoreAndMultisampleResolve, a, 3);
        colorPass(cb, MTLLoadActionLoad, MTLStoreActionStoreAndMultisampleResolve, a, 0);
        finish(cb);
        const auto after = readStats();
        const auto events = eventsSince(traceStart);
        require(after.renders - before.renders == 1 && after.resolves - before.resolves == 1 &&
                count(events, aAddr, false) == 1 && count(events, mAddr, true) == 1 &&
                events.size() == 2, "dm186 the same resolve target twice merges to one pass and one resolve");
        printf("dm-186 same resolve target twice: 1 pass, 1 resolve\n");
    }
    // 3. Clear vs Load in pass 2: Load merges and the merged pass keeps the store; Clear is a clear
    //    at the boundary and starts a new GPU pass.
    {
        const auto before = readStats();
        const auto traceStart = dm05Fixture::readTrace().size();
        auto cb = [queue commandBuffer];
        colorPass(cb, MTLLoadActionClear, MTLStoreActionStore, nil, 4);
        colorPass(cb, MTLLoadActionLoad, MTLStoreActionMultisampleResolve, b, 0);
        finish(cb);
        const auto after = readStats();
        const auto events = eventsSince(traceStart);
        require(after.renders - before.renders == 1 && count(events, bAddr, false) == 1 &&
                count(events, mAddr, true) == 1 && events.size() == 2,
                "dm186 a Load pass merges and keeps the earlier Store");
    }
    {
        const auto before = readStats();
        const auto traceStart = dm05Fixture::readTrace().size();
        auto cb = [queue commandBuffer];
        colorPass(cb, MTLLoadActionClear, MTLStoreActionStore, nil, 5);
        colorPass(cb, MTLLoadActionClear, MTLStoreActionMultisampleResolve, b, 0);
        finish(cb);
        const auto after = readStats();
        const auto events = eventsSince(traceStart);
        require(after.renders - before.renders == 2 && count(events, bAddr, false) == 1 &&
                count(events, mAddr, true) == 1 && events.size() == 2,
                "dm186 a Clear pass takes the boundary");
    }
    // 4. Depth resolve follows the same rules: a repeated depth target merges, another depth
    //    target keeps its own pass and both resolves.
    {
        const auto before = readStats();
        const auto traceStart = dm05Fixture::readTrace().size();
        auto cb = [queue commandBuffer];
        depthPass(cb, MTLLoadActionClear, MTLLoadActionClear, da, 6);
        depthPass(cb, MTLLoadActionLoad, MTLLoadActionLoad, da, 0);
        finish(cb);
        const auto after = readStats();
        const auto events = eventsSince(traceStart);
        require(after.renders - before.renders == 1 && count(events, daAddr, false) == 1 &&
                count(events, dAddr, true) == 1 && count(events, mAddr, true) == 1 &&
                events.size() == 3, "dm186 a repeated depth resolve merges to one pass");
        printf("dm-186 depth resolve same target: 1 pass\n");
    }
    {
        const auto before = readStats();
        const auto traceStart = dm05Fixture::readTrace().size();
        auto cb = [queue commandBuffer];
        depthPass(cb, MTLLoadActionClear, MTLLoadActionClear, da, 7);
        depthPass(cb, MTLLoadActionLoad, MTLLoadActionLoad, db, 0);
        finish(cb);
        const auto after = readStats();
        const auto events = eventsSince(traceStart);
        // The drawless pass elides the unchanged color load/store, so only the first pass stores M.
        require(after.renders - before.renders == 2 && count(events, daAddr, false) == 1 &&
                count(events, dbAddr, false) == 1 && count(events, dAddr, true) == 2 &&
                count(events, mAddr, true) == 1 && events.size() == 5,
                "dm186 different depth resolve targets keep two passes");
    }
    // 5. Three passes: a store, a resolve and a repeated resolve merge to one pass and one resolve;
    //    a store, a store and a final resolve keep the middle store.
    {
        const auto before = readStats();
        const auto traceStart = dm05Fixture::readTrace().size();
        auto cb = [queue commandBuffer];
        colorPass(cb, MTLLoadActionClear, MTLStoreActionStore, nil, 8);
        colorPass(cb, MTLLoadActionLoad, MTLStoreActionStoreAndMultisampleResolve, a, 0);
        colorPass(cb, MTLLoadActionLoad, MTLStoreActionStoreAndMultisampleResolve, a, 0);
        finish(cb);
        const auto after = readStats();
        const auto events = eventsSince(traceStart);
        require(after.renders - before.renders == 1 && after.resolves - before.resolves == 1 &&
                count(events, aAddr, false) == 1 && count(events, mAddr, true) == 1 &&
                events.size() == 2, "dm186 three passes with a repeated resolve merge to one pass");
    }
    {
        const auto before = readStats();
        const auto traceStart = dm05Fixture::readTrace().size();
        auto cb = [queue commandBuffer];
        colorPass(cb, MTLLoadActionClear, MTLStoreActionStore, nil, 9);
        colorPass(cb, MTLLoadActionLoad, MTLStoreActionStore, nil, 0);
        colorPass(cb, MTLLoadActionLoad, MTLStoreActionMultisampleResolve, a, 0);
        finish(cb);
        const auto after = readStats();
        const auto events = eventsSince(traceStart);
        require(after.renders - before.renders == 1 && count(events, aAddr, false) == 1 &&
                count(events, mAddr, true) == 1 && events.size() == 2,
                "dm186 three passes ending in a resolve keep the middle store");
        printf("dm-186 three passes: store + resolve + resolve and store + store + resolve merge to 1 pass\n");
    }
    // 6. An earlier resolve that the later store action does not repeat takes the boundary.
    {
        const auto before = readStats();
        const auto traceStart = dm05Fixture::readTrace().size();
        auto cb = [queue commandBuffer];
        colorPass(cb, MTLLoadActionClear, MTLStoreActionStoreAndMultisampleResolve, a, 10);
        colorPass(cb, MTLLoadActionLoad, MTLStoreActionStore, nil, 0);
        finish(cb);
        const auto after = readStats();
        const auto events = eventsSince(traceStart);
        // The drawless store pass elides its unchanged color load/store, so the first pass's store
        // is the only backing store event.
        require(after.renders - before.renders == 2 && count(events, aAddr, false) == 1 &&
                count(events, mAddr, true) == 1 && events.size() == 2,
                "dm186 an unrepeated resolve keeps the boundary");
    }
    puts("dm-186 render pass merge actions: Dawn sequence, Clear vs Load, same/different resolve targets, depth resolve, three passes");
}
