/* SPDX-License-Identifier: MIT */
// dm-122: dual-source blending through the Metal objects (Chromium's Skia Graphite, W-089). A Source1
// blend factor of the descriptor reaches the four enable bits of its own draw and of no other, and
// the two mistakes Metal names come back as errors. The mock runs no shaders: the picture is
// tooling/metal/probes/dualsource, on a tablet.

namespace dm122Fixture {

// The last value of each register at every draw of the submitted IBs that set the shader's outputs.
std::vector<std::map<uint32_t, uint32_t>> drawsSince(size_t start)
{
    constexpr uint32_t kSpPsOutputCntl = 0xa98c;
    std::vector<std::map<uint32_t, uint32_t>> draws;
    const auto records = dm05Fixture::readTrace();
    for (size_t r = start; r < records.size(); ++r) {
        if (records[r].meta.kind != uint32_t(DMTraceKind::ib))
            continue;
        std::vector<uint32_t> words(records[r].data.size() / sizeof(uint32_t));
        if (!words.empty())
            std::memcpy(words.data(), records[r].data.data(), words.size() * sizeof(uint32_t));
        std::map<uint32_t, uint32_t> state;
        for (size_t i = 0; i < words.size();) {
            const bool registers = pkt_is_type4(words[i]);
            require(registers || pkt_is_type7(words[i]), "dm122 PM4 packet");
            const size_t count = registers ? type4_pkt_size(words[i]) : type7_pkt_size(words[i]);
            require(i + 1 + count <= words.size(), "dm122 truncated PM4 packet");
            for (size_t j = 0; registers && j < count; ++j)
                state[type4_pkt_offset(words[i]) + uint32_t(j)] = words[i + 1 + j];
            if (!registers && cp_type7_opcode(words[i]) == CP_DRAW_INDX_OFFSET && state.contains(kSpPsOutputCntl))
                draws.push_back(state);
            i += 1 + count;
        }
    }
    return draws;
}

} // namespace dm122Fixture

static void dm122(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    const auto make = [&](NSString* fragment, unsigned samples, unsigned targets, bool dual, NSError** error) {
        auto* d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [shaders newFunctionWithName:@"dual_source_vs"];
        d.fragmentFunction = [shaders newFunctionWithName:fragment];
        require(d.vertexFunction && d.fragmentFunction, "dm122 functions");
        d.rasterSampleCount = samples;
        for (unsigned i = 0; i < targets; ++i)
            d.colorAttachments[i].pixelFormat = MTLPixelFormatBGRA8Unorm;
        auto* color = d.colorAttachments[0];
        color.blendingEnabled = dual;
        color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSource1Color;
        color.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSource1Alpha;
        return [device newRenderPipelineStateWithDescriptor:d error:error];
    };

    for (const unsigned samples : {1u, 4u}) {
        NSError* error = nil;
        auto plain = make(@"dual_source_first_fs", samples, 1, false, &error);
        auto dual = make(@"dual_source_fs", samples, 1, true, &error);
        require(plain && dual, error.localizedDescription.UTF8String ?: "dm122 pipelines");
        auto* spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                        width:64 height:64 mipmapped:NO];
        spec.usage = MTLTextureUsageRenderTarget;
        spec.storageMode = MTLStorageModePrivate;
        auto resolve = [device newTextureWithDescriptor:spec];
        spec.textureType = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
        spec.sampleCount = samples;
        auto target = [device newTextureWithDescriptor:spec];
        require(target && resolve, "dm122 targets");
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = samples > 1 ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
        if (samples > 1)
            pass.colorAttachments[0].resolveTexture = resolve;
        const auto start = dm05Fixture::readTrace().size();
        auto commands = [queue commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        const std::array<float, 16 * 8> cells{};
        for (id<MTLRenderPipelineState> state in @[plain, dual, plain]) {
            [encoder setRenderPipelineState:state];
            [encoder setVertexBytes:cells.data() length:sizeof(cells) atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:16];
        }
        [encoder endEncoding];
        finish(commands);
        const auto draws = dm122Fixture::drawsSince(start);
        require(!draws.empty() && draws.size() % 3 == 0, "dm122 three draws in each rendering IB");
        for (size_t i = 0; i < draws.size(); ++i) {
            const uint32_t on = i % 3 == 1;
            const auto bit = [&](uint32_t reg, unsigned at) { return draws[i].at(reg) >> at & 1; };
            require(bit(0xa98c, 0) == on && bit(0x880b, 0) == on, "dm122 PS_OUTPUT_CNTL.DUAL_COLOR_IN_ENABLE (SP, RB)");
            require(bit(0xa989, 9) == on && bit(0x8865, 9) == on, "dm122 BLEND_CNTL.DUAL_COLOR_IN_ENABLE (SP, RB)");
        }
        printf("dm-122: %u samples, %zu draws, the second colour is on for the Source1 pipeline only\n", samples, draws.size());
    }

    // Chrome's and Electron's own Skia Graphite pipeline: one BGRA8 target, 4 samples, depth and stencil.
    auto graphite = library(device, [[@(argv[2]) stringByDeletingLastPathComponent]
        stringByAppendingPathComponent:@"GraphiteDualSource.metallib"].UTF8String);
    for (NSString* version in @[@"chrome", @"electron"]) {
        auto* d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [graphite newFunctionWithName:[version stringByAppendingString:@"_vs::dawn_entry_point"]];
        d.fragmentFunction = [graphite newFunctionWithName:[version stringByAppendingString:@"_fs::dawn_entry_point"]];
        d.rasterSampleCount = 4;
        d.depthAttachmentPixelFormat = d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        auto* color = d.colorAttachments[0];
        color.pixelFormat = MTLPixelFormatBGRA8Unorm;
        color.blendingEnabled = YES;
        color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSource1Color;
        color.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSource1Alpha;
        NSError* error = nil;
        MTLRenderPipelineReflection* reflection = nil;
        auto state = [device newRenderPipelineStateWithDescriptor:d options:MTLPipelineOptionBindingInfo
                                                       reflection:&reflection error:&error];
        require(state && reflection, error.localizedDescription.UTF8String ?: "dm122 Graphite's pipeline");
        printf("dm-122: %s's Graphite pipeline is made\n", version.UTF8String);
    }

    const auto refused = [&](NSString* fragment, unsigned targets, const char* words) {
        NSError* error = nil;
        auto state = make(fragment, 1, targets, true, &error);
        require(!state && error && [error.localizedDescription containsString:@(words)], words);
    };
    refused(@"dual_source_first_fs", 1, "Fragment shader does not write to render target color(0), index(1)");
    refused(@"dual_source_mrt_fs", 2, "Dual source blending is used in combination with multiple render targets");
    printf("dm-122: Metal's two errors come back in Metal's words\n");
}
