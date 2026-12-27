/* SPDX-License-Identifier: MIT */
// dm-236: rasterizationEnabled = NO through the Metal objects, in a pass without attachments whose sample
// count is defaultRasterSampleCount. The first draw discards the primitive stream, the second does not.

static void dm236(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto* vertex = [MTLVertexDescriptor new];
    vertex.attributes[0].format = MTLVertexFormatFloat4;
    vertex.attributes[3].format = MTLVertexFormatFloat2;
    vertex.attributes[3].offset = 16;
    vertex.layouts[0].stride = 24;
    const auto pipeline = [&](bool rasterizes) {
        auto* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = [shaders newFunctionWithName:@"quad_vs"];
        descriptor.vertexDescriptor = vertex;
        descriptor.rasterSampleCount = 4;
        descriptor.rasterizationEnabled = rasterizes;
        NSError* error = nil;
        auto state = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        require(state != nil, error.localizedDescription.UTF8String ?: "dm236 pipeline");
        return state;
    };
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.renderTargetWidth = pass.renderTargetHeight = 16;
    pass.defaultRasterSampleCount = 4;
    auto commands = [[device newCommandQueue] commandBuffer];
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    require(encoder != nil, "dm236 encoder without attachments");
    const std::array<float, 18> vertices{};
    [encoder setVertexBytes:vertices.data() length:sizeof(vertices) atIndex:0];
    for (const bool rasterizes : {false, true}) {
        [encoder setRenderPipelineState:pipeline(rasterizes)];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [encoder endEncoding];
    finish(commands);

    std::vector<uint32_t> discards;
    bool four = false;
    for (const auto& record : dm05Fixture::readTrace()) {
        if (record.meta.kind != uint32_t(DMTraceKind::ib))
            continue;
        std::vector<uint32_t> words(record.data.size() / sizeof(uint32_t));
        if (!words.empty())
            std::memcpy(words.data(), record.data.data(), words.size() * sizeof(uint32_t));
        for (size_t i = 0; i < words.size();) {
            const bool registers = pkt_is_type4(words[i]);
            require(registers || pkt_is_type7(words[i]), "dm236 PM4 packet");
            const size_t count = registers ? type4_pkt_size(words[i]) : type7_pkt_size(words[i]);
            require(i + 1 + count <= words.size(), "dm236 truncated PM4 packet");
            for (size_t j = 0; registers && j < count; ++j) {
                const uint32_t reg = type4_pkt_offset(words[i]) + uint32_t(j);
                if (reg == 0x930d) // VPC_RAST_STREAM_CNTL, DISCARD is bit 2
                    discards.push_back(words[i + 1 + j]);
                four |= reg == 0x8802 && (words[i + 1 + j] & 3) == 2; // RB_RAS_MSAA_CNTL: MSAA_FOUR
            }
            i += 1 + count;
        }
    }
    require(discards == std::vector<uint32_t>{4, 0}, "dm236 the first draw alone discards");
    require(four, "dm236 the pass has four samples");
    printf("dm-236: rasterizationEnabled = NO and defaultRasterSampleCount in a pass without attachments\n");
}
