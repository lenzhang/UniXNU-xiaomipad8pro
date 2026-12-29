/* SPDX-License-Identifier: MIT */
// dm-252: rasterization rate maps (DirectRateMap.inc). What a map answers, the fragment sizes it makes of its samples, the
// registers of the draws of a pass that has it, and which passes keep a fragment for each pixel. The mock runs no shaders:
// the picture needs a tablet.

static void dm252(id<MTLDevice> device, char** argv)
{
    require([device supportsRasterizationRateMapWithLayerCount:1] && [device supportsRasterizationRateMapWithLayerCount:2] &&
            ![device supportsRasterizationRateMapWithLayerCount:0] && ![device supportsRasterizationRateMapWithLayerCount:3] &&
            [[(id)device valueForKey:@"maxRasterizationRateLayerCount"] unsignedIntegerValue] == 2 &&
            [[(id)device valueForKey:@"supportsVariableRateRasterization"] boolValue], "dm252 the device has maps of one and two layers");

    using Samples = std::vector<float>;
    const auto layer = [](const Samples& across, const Samples& down) {
        return [[MTLRasterizationRateLayerDescriptor alloc] initWithSampleCount:MTLSizeMake(across.size(), down.size(), 0)
                                                                     horizontal:across.data() vertical:down.data()];
    };
    const auto map = [&](NSUInteger width, NSUInteger height, NSArray<MTLRasterizationRateLayerDescriptor*>* layers) {
        auto* descriptor = [MTLRasterizationRateMapDescriptor rasterizationRateMapDescriptorWithScreenSize:MTLSizeMake(width, height, 0)];
        for (NSUInteger i = 0; i < layers.count; ++i)
            [descriptor setLayer:layers[i] atIndex:i];
        descriptor.label = @"rates";
        return [device newRasterizationRateMapWithDescriptor:descriptor];
    };
    auto falling = map(256, 128, @[layer({1, 0.1f, 0.1f}, {0.4f, 0.4f}), layer({1}, {1})]);
    require(falling != nil, "dm252 a map of two layers");
    const MTLSize physical = [falling physicalSizeForLayer:1], screen = falling.screenSize;
    require(falling.device == device && [falling.label isEqual:@"rates"] && falling.layerCount == 2 &&
            screen.width == 256 && screen.height == 128 && physical.width == 256 && physical.height == 128 &&
            falling.physicalGranularity.width == 32, "dm252 a map squeezes nothing");
    const auto there = [falling mapScreenToPhysicalCoordinates:MTLCoordinate2DMake(130.5f, 7.25f) forLayer:0];
    const auto back = [falling mapPhysicalToScreenCoordinates:there forLayer:0];
    require(there.x == 130.5f && there.y == 7.25f && back.x == there.x && back.y == there.y, "dm252 coordinates stay");

    // What a shader decodes: Metal's bytes, inside the caller's room only.
    const MTLSizeAndAlign data = falling.parameterBufferSizeAndAlign;
    require(data.size == 24624 && data.align == 4, "dm252 the size of the parameter data");
    auto parameters = [device newBufferWithLength:data.size + 512 options:MTLResourceStorageModeShared];
    auto* const bytes = static_cast<uint8_t*>(parameters.contents);
    std::memset(bytes, 0xa5, parameters.length);
    [falling copyParameterDataToBuffer:parameters offset:256];
    const auto kept = [&](size_t from, size_t to) { return std::all_of(bytes + from, bytes + to, [](uint8_t b) { return b == 0xa5; }); };
    require(kept(0, 256) && kept(256 + data.size, parameters.length) && !kept(256, 256 + 64), "dm252 the parameter data");
    std::memset(bytes, 0xa5, parameters.length);
    [falling copyParameterDataToBuffer:parameters offset:1024];
    require(kept(0, parameters.length), "dm252 parameter data that does not fit is not written");

    NSError* error = nil;
    auto decoder = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void decode(constant rasterization_rate_map_data& data [[buffer(0)]], device float2* out [[buffer(1)]],\n"
        "                   uint2 at [[thread_position_in_grid]]) {\n"
        "    rasterization_rate_map_decoder map(data);\n"
        "    out[at.x] = map.map_physical_to_screen_coordinates(map.map_screen_to_physical_coordinates(float2(at) + 0.5f));\n"
        "}\n" options:nil error:&error];
    require(decoder && [device newComputePipelineStateWithFunction:[decoder newFunctionWithName:@"decode"] error:&error],
            error.localizedDescription.UTF8String ?: "dm252 a shader that decodes a map");

    // The fragments of each 8 by 8 pixels: the width's logarithm times four plus the height's.
    const auto rates = [](id<MTLRasterizationRateMap> of) { return (id<MTLBuffer>)[(id)of valueForKey:@"rates"]; };
    const auto row = [&](id<MTLRasterizationRateMap> of, NSUInteger y) {
        const auto pitch = [[(id)of valueForKey:@"pitch"] unsignedIntegerValue], across = [[(id)of valueForKey:@"across"] unsignedIntegerValue];
        const auto* first = static_cast<const uint8_t*>(rates(of).contents) + y * pitch;
        return std::vector<uint8_t>(first, first + across);
    };
    std::vector<uint8_t> want(32, 9);
    std::fill_n(want.begin(), 14, 5);
    std::fill_n(want.begin(), 9, 1);
    require(row(falling, 0) == want && row(falling, 15) == want, "dm252 one, two and four pixels across, two down");
    auto wide = map(60, 20, @[layer({0.1f}, {1})]);
    require(row(wide, 0) == std::vector<uint8_t>(8, 4) && row(wide, 2) == std::vector<uint8_t>(8, 4),
            "dm252 no fragment is four pixels by one");
    auto best = map(256, 128, @[layer({1, 0.6f}, {1})]);
    require(best && !rates(best), "dm252 a map of full quality has no rates");
    Samples peak(13, 0.f);
    peak[5] = 1;   // at pixel 10 of 24; there is no quality at pixels 8 and 16
    require(row(map(24, 8, @[layer(peak, {0})]), 0) == std::vector<uint8_t>({10, 1, 10}), "dm252 a peak inside a texel counts");

    require(!map(0, 8, @[layer({1}, {1})]) && !map(16385, 8, @[layer({1}, {1})]) && !map(8, 8, @[]) &&
            !map(8, 8, @[layer({1}, {1}), layer({1}, {1}), layer({1}, {1})]), "dm252 what no map can be");

    // The registers of each draw (a6xx.xml, A8XX).
    constexpr uint32_t rbConfig = 0x88f4, dimension = 0x808f, base = 0x8090, pitch = 0x8092, attachment = 1u << 5;
    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    struct Pass {
        const char* name;
        id<MTLRasterizationRateMap> map;
        NSUInteger width, height, samples, layers;
        bool rated;
    };
    const Pass passes[] = {
        {"a map", falling, 256, 128, 1, 1, true},
        {"no map after one", nil, 256, 128, 1, 1, false},
        {"four samples", falling, 256, 128, 4, 1, true},
        {"smaller than the screen", falling, 200, 64, 1, 1, true},
        {"larger than the screen", falling, 256, 136, 1, 1, false},
        {"two layers", falling, 256, 128, 1, 2, false},
        {"full quality", best, 256, 128, 1, 1, false},
    };
    for (const auto& p : passes) {
        auto* d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [shaders newFunctionWithName:@"dual_source_vs"];
        d.fragmentFunction = [shaders newFunctionWithName:@"dual_source_first_fs"];
        d.rasterSampleCount = p.samples;
        d.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        auto state = [device newRenderPipelineStateWithDescriptor:d error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm252 pipeline");
        auto* spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:p.width height:p.height mipmapped:NO];
        spec.usage = MTLTextureUsageRenderTarget;
        spec.storageMode = MTLStorageModePrivate;
        spec.textureType = p.samples > 1 ? MTLTextureType2DMultisample : p.layers > 1 ? MTLTextureType2DArray : MTLTextureType2D;
        spec.sampleCount = p.samples;
        spec.arrayLength = p.layers;
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = [device newTextureWithDescriptor:spec];
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.renderTargetArrayLength = p.layers > 1 ? p.layers : 0;
        pass.rasterizationRateMap = p.map;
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
        size_t rated = 0;
        for (const auto& regs : draws) {
            const auto value = [&](uint32_t reg) { return regs.contains(reg) ? regs.at(reg) : 0; };
            if (!(value(rbConfig) & attachment))
                continue;
            ++rated;
            require((uint64_t(value(base + 1)) << 32 | value(base)) == rates(p.map).gpuAddress && value(dimension) == (16u << 16 | 32) &&
                    value(pitch) == (64 / 64 | (64 * 16 / 64) << 10), (std::string("dm252 the map's image of rates: ") + p.name).c_str());
        }
        printf("dm-252: %s, %zu draws, %zu with rates\n", p.name, draws.size(), rated);
        require(draws.size() >= 2 && (p.rated ? rated == 2 : rated == 0), (std::string("dm252 the draws with rates: ") + p.name).c_str());
    }
}
