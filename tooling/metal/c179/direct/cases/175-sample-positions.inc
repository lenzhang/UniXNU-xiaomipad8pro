/* SPDX-License-Identifier: MIT */
// dm-175: programmable sample positions (WI-F4). The device answers YES, maxCustomSamplePositions 4 (the A830 takes custom
// positions for 2 and 4 samples, Turnip's sampleLocationSampleCounts), the standard positions are the hardware's, and a
// pass's -setSamplePositions:count: reaches GRAS_SC / RB MSAA_SAMPLE_POS_CNTL.LOCATION_ENABLE and PROGRAMMABLE_MSAA_POS_0
// of every draw of that pass and of no other (a later pass without positions writes LOCATION_ENABLE 0). The mock runs no
// shaders: the picture is the capnative probe rows cap.samplepos.*, on a tablet.

static void dm175(id<MTLDevice> device, char** argv)
{
    require(device.programmableSamplePositionsSupported && [[(id)device valueForKey:@"supportsProgrammableSamplePositions"] boolValue],
            "dm175 programmable sample positions must answer YES");
    require([[(id)device valueForKey:@"maxCustomSamplePositions"] unsignedIntegerValue] == 4,
            "dm175 maxCustomSamplePositions must be the largest sample count with custom positions");
    MTLSamplePosition standard[4];
    [device getDefaultSamplePositions:standard count:4];
    require(standard[0].x == 0.375f && standard[0].y == 0.125f && standard[3].x == 0.625f && standard[3].y == 0.875f,
            "dm175 standard 4x positions");

    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    constexpr uint32_t grasCntl = 0x8237, grasPos = 0x8238, rbCntl = 0x8804, rbPos = 0x8805, enable = 1u << 1;
    struct Pass {
        unsigned samples;
        std::vector<MTLSamplePosition> positions;
        uint32_t pos0;   // 0: no custom positions
    };
    const Pass passes[] = {
        {4, {{0.0625f, 0.125f}, {0.5f, 0.9375f}, {0.25f, 0.75f}, {0.9375f, 0.f}}, 0x0fc4f821},
        {4, {}, 0},   // the next pass on the same queue: the standard positions again
        {2, {{0.5f, 0.0625f}, {0.f, 0.5f}}, 0x00008018},
    };
    for (const auto& p : passes) {
        auto* d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [shaders newFunctionWithName:@"dual_source_vs"];
        d.fragmentFunction = [shaders newFunctionWithName:@"dual_source_first_fs"];
        require(d.vertexFunction && d.fragmentFunction, "dm175 functions");
        d.rasterSampleCount = p.samples;
        d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        NSError* error = nil;
        auto state = [device newRenderPipelineStateWithDescriptor:d error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm175 pipeline");
        auto* spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                        width:64 height:64 mipmapped:NO];
        spec.usage = MTLTextureUsageRenderTarget;
        spec.storageMode = MTLStorageModePrivate;
        auto resolve = [device newTextureWithDescriptor:spec];
        spec.textureType = MTLTextureType2DMultisample;
        spec.sampleCount = p.samples;
        auto target = [device newTextureWithDescriptor:spec];
        require(target && resolve, "dm175 targets");
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].resolveTexture = resolve;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        if (!p.positions.empty())
            [pass setSamplePositions:p.positions.data() count:p.positions.size()];
        const auto start = dm05Fixture::readTrace().size();
        auto commands = [queue commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        const std::array<float, 16 * 8> cells{};
        [encoder setRenderPipelineState:state];
        [encoder setVertexBytes:cells.data() length:sizeof(cells) atIndex:0];
        for (int i = 0; i < 2; ++i)
            [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:16];
        [encoder endEncoding];
        finish(commands);
        const auto draws = dm123Fixture::drawsSince(start);
        require(!draws.empty(), "dm175 the pass reached the engine");
        for (const auto& regs : draws) {
            const uint32_t want = p.pos0 ? enable : 0;
            require(regs.contains(grasCntl) && regs.contains(rbCntl) && regs.at(grasCntl) == want && regs.at(rbCntl) == want,
                    "dm175 MSAA_SAMPLE_POS_CNTL.LOCATION_ENABLE (GRAS_SC, RB) follows the pass");
            if (p.pos0)
                require(regs.at(grasPos) == p.pos0 && regs.at(rbPos) == p.pos0,
                        "dm175 PROGRAMMABLE_MSAA_POS_0 (GRAS_SC, RB) carries the pass's positions");
            else
                require(!regs.contains(grasPos) && !regs.contains(rbPos), "dm175 a pass without positions writes none");
        }
        printf("dm-175: %u samples, %zu positions, %zu draws, POS_0 0x%08x\n", p.samples, p.positions.size(), draws.size(),
               p.pos0);
    }
}
