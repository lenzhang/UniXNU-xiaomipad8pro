/* SPDX-License-Identifier: MIT */
// dm-129: 8x MSAA through the Metal objects (W-158). 8x RGBA8 and RGBA16Float
// targets, resolve and store-and-resolve passes, the sample registers in the
// recorded stream, and the 128-bit format refusal with the 64-bit depth allow.

namespace dm129Fixture {

std::vector<std::map<uint32_t, uint32_t>> ibRecords()
{
    std::vector<std::map<uint32_t, uint32_t>> streams;
    for (const auto& record : dm05Fixture::readTrace()) {
        if (record.meta.kind != uint32_t(DMTraceKind::ib))
            continue;
        std::vector<uint32_t> words(record.data.size() / sizeof(uint32_t));
        if (!words.empty())
            std::memcpy(words.data(), record.data.data(), words.size() * sizeof(uint32_t));
        std::map<uint32_t, uint32_t> regs;
        for (size_t i = 0; i < words.size();) {
            const bool registers = pkt_is_type4(words[i]);
            require(registers || pkt_is_type7(words[i]), "dm129 PM4 packet");
            const size_t count = registers ? type4_pkt_size(words[i]) : type7_pkt_size(words[i]);
            require(i + 1 + count <= words.size(), "dm129 truncated PM4 packet");
            if (registers)
                for (size_t j = 0; j < count; ++j)
                    regs[type4_pkt_offset(words[i]) + uint32_t(j)] = words[i + 1 + j];
            i += 1 + count;
        }
        streams.push_back(std::move(regs));
    }
    return streams;
}

bool hasRegister(const std::vector<std::map<uint32_t, uint32_t>>& streams, uint32_t reg,
                 uint32_t mask, uint32_t value)
{
    for (const auto& stream : streams) {
        const auto found = stream.find(reg);
        if (found != stream.end() && (found->second & mask) == value)
            return true;
    }
    return false;
}

} // namespace dm129Fixture

static void dm129(id<MTLDevice> device, char** argv)
{
    using namespace dm129Fixture;
    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    require(shaders && queue, "dm129 library and queue");
    require([device supportsTextureSampleCount:8], "dm129 device answers 8 samples");
    const auto texture = [&](MTLPixelFormat format, NSUInteger samples) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                        width:16 height:16 mipmapped:NO];
        desc.textureType = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
        desc.sampleCount = samples;
        desc.usage = MTLTextureUsageRenderTarget;
        desc.storageMode = MTLStorageModePrivate;
        return [device newTextureWithDescriptor:desc];
    };
    auto* descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [shaders newFunctionWithName:@"quad_vs"];
    descriptor.fragmentFunction = [shaders newFunctionWithName:@"msaa8_fs"];
    descriptor.rasterSampleCount = 8;
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    auto* vertex = [MTLVertexDescriptor new];
    vertex.attributes[0].format = MTLVertexFormatFloat4;
    vertex.attributes[3].format = MTLVertexFormatFloat2;
    vertex.attributes[3].offset = 16;
    vertex.layouts[0].stride = 24;
    descriptor.vertexDescriptor = vertex;

    for (MTLPixelFormat format : {MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Float}) {
        auto msaa = texture(format, 8);
        auto resolved = texture(format, 1);
        require(msaa && resolved, "dm129 8x target and resolve");
        descriptor.colorAttachments[0].pixelFormat = format;
        NSError* error = nil;
        auto pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        require(pipeline != nil, error.localizedDescription.UTF8String ?: "dm129 8x pipeline");
        for (auto action : {MTLStoreActionMultisampleResolve, MTLStoreActionStoreAndMultisampleResolve}) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = msaa;
            pass.colorAttachments[0].resolveTexture = resolved;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = action;
            auto commands = [queue commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            require(encoder != nil, "dm129 8x render encoder");
            [encoder setRenderPipelineState:pipeline];
            const std::array<float, 18> vertices{};
            [encoder setVertexBytes:vertices.data() length:sizeof(vertices) atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
            finish(commands);
        }
    }
    for (MTLPixelFormat format : {MTLPixelFormatRGBA32Float, MTLPixelFormatRGBA32Uint,
                                  MTLPixelFormatRGBA32Sint})
        require(texture(format, 8) == nil, "dm129 128-bit format refused at 8x");
    require(texture(MTLPixelFormatDepth32Float, 8) != nil, "dm129 Depth32Float allowed at 8x");
    require(texture(MTLPixelFormatRGBA16Float, 8) != nil, "dm129 RGBA16Float allowed at 8x");

    const auto streams = ibRecords();
    bool draw = false;
    for (const auto& state : streams) {
        if (!state.contains(0x8232))
            continue;
        draw = true;
        require(((state.at(0x8232) >> 0) & 3) == 3 && ((state.at(0x8233) >> 0) & 3) == 3 &&
                ((state.at(0x8802) >> 0) & 3) == 3 && ((state.at(0x8803) >> 0) & 3) == 3 &&
                ((state.at(0xb300) >> 0) & 3) == 3 && ((state.at(0xb301) >> 0) & 3) == 3,
                "dm129 8x sample registers are MSAA_EIGHT");
    }
    require(draw, "dm129 recorded a draw with the 8x sample state");
    require(hasRegister(streams, 0x88d5, 0x18, 0x18), "dm129 8x GMEM resolve is MSAA_EIGHT");
    require(hasRegister(streams, 0x88d7, 0x18, 0x18), "dm129 8x backing store keeps eight samples");
    require(hasRegister(streams, 0xb2c0, 0xc000, 0xc000) && hasRegister(streams, 0xb2c0, 1u << 18, 1u << 18),
            "dm129 RGBA16Float 8x A2D resolve selects MSAA_EIGHT and averaging");
    printf("dm-129: 8x targets, resolve/store-and-resolve, sample registers and the 128-bit refusal\n");
}
