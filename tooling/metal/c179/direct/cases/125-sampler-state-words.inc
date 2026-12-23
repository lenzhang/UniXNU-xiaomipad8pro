/* SPDX-License-Identifier: MIT */
// W-136 S12 and S14: what the front end makes of an MTLSamplerDescriptor's border colour and reduction mode, read
// from what the engine packs (the mock runs no shader, so the words are the observable).
//  - A render draw's sampler slot in the bindless heap (TEX_SAMP_0..3, the host mock's draw record): TEX_SAMP_2 holds
//    the fast border colour (bit 0 enable, bits 2:1 tex::BorderColor) and TEX_SAMP_1 bits 25:24 REDUCTION_MODE, as
//    Turnip writes them (tu_sampler.cc: the fast border colour, and REDUCTION_MODE for a non-average mode). The border
//    colour belongs to ClampToBorderColor only: ClampToZero reads transparent black whatever borderColor says.
//  - A compute dispatch's sampler slot (the compute mock keeps TEX_SAMP_0 and TEX_SAMP_1 of each, MockDispatch samplers
//    and sampler_lods): TEX_SAMP_1 bits 25:24, the reduction the sampler word carried to pack_sampler.
// The front end before the change gave every render sampler transparent black and the weighted average, and every
// compute sampler the weighted average. (The compute border colour was mapped before; tablet row bordercs, S18.)

namespace dm125Fixture {

struct Row {
    const char* name;
    MTLSamplerAddressMode address;
    MTLSamplerBorderColor border;
    NSUInteger reduction;          // MTLSamplerReductionMode
    uint32_t renderBorder;         // TEX_SAMP_2 expected: fast border enable | tex::BorderColor << 1
};

constexpr std::array rows{
    Row{"border opaque white, minimum", MTLSamplerAddressModeClampToBorderColor, MTLSamplerBorderColorOpaqueWhite, 1,
        1u | 3u << 1},
    Row{"border opaque black, maximum", MTLSamplerAddressModeClampToBorderColor, MTLSamplerBorderColorOpaqueBlack, 2,
        1u | 1u << 1},
    Row{"border transparent black, average", MTLSamplerAddressModeClampToBorderColor,
        MTLSamplerBorderColorTransparentBlack, 0, 1u},
    Row{"clamp to zero with opaque white", MTLSamplerAddressModeClampToZero, MTLSamplerBorderColorOpaqueWhite, 0, 1u},
};

MTLSamplerDescriptor* descriptor(const Row& row)
{
    auto* desc = [MTLSamplerDescriptor new];
    desc.minFilter = MTLSamplerMinMagFilterLinear;
    desc.magFilter = MTLSamplerMinMagFilterLinear;
    desc.sAddressMode = row.address;
    desc.tAddressMode = row.address;
    desc.borderColor = row.border;
    if (@available(macOS 26.0, *))
        desc.reductionMode = MTLSamplerReductionMode(row.reduction);
    return desc;
}

void render(id<MTLDevice> device, id<MTLLibrary> shaders, const Row& row)
{
    const auto record = symbol<decltype(&::piano_phase3_host_record_kernel)>("piano_phase3_host_record_kernel");
    const auto draws = symbol<decltype(&::piano_phase3_host_kernel_draws)>("piano_phase3_host_kernel_draws");
    require(record && draws, "dm125 the host transport lacks the kernel draw record");
    auto* targetSpec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                          width:32 height:32 mipmapped:NO];
    targetSpec.usage = MTLTextureUsageRenderTarget;
    targetSpec.storageMode = MTLStorageModePrivate;
    auto* sourceSpec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                          width:4 height:4 mipmapped:NO];
    auto target = [device newTextureWithDescriptor:targetSpec];
    auto source = [device newTextureWithDescriptor:sourceSpec];
    auto sampler = [device newSamplerStateWithDescriptor:descriptor(row)];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    const auto pipe = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    require(target && source && sampler && vertex, "dm125 render resources");

    record(true);
    auto command = [[device newCommandQueue] commandBuffer];
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto encoder = [command renderCommandEncoderWithDescriptor:pass];
    require(encoder != nil, "dm125 render encoder");
    [encoder setRenderPipelineState:pipe];
    [encoder setVertexBuffer:vertex offset:0 atIndex:0];
    const std::array<float, 4> offset{}, tint{1.f, 1.f, 1.f, 1.f};
    [encoder setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
    [encoder setFragmentBytes:tint.data() length:sizeof(tint) atIndex:4];
    [encoder setFragmentTexture:source atIndex:0];
    [encoder setFragmentSamplerState:sampler atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    require(command.status == MTLCommandBufferStatusCompleted && !command.error, "dm125 the render draw did not complete");
    std::array<DirectHostKernelDraw, 4> out{};
    const auto count = draws(out.data(), out.size());
    record(false);
    require(count == 1 && out[0].samplerCount == 1, "dm125 one draw with one sampler slot in its heaps");
    const auto& words = out[0].samplers[0];
    const uint32_t reduction = (words[1] >> 24) & 3;
    printf("dm-125 render %-36s TEX_SAMP %08x %08x %08x %08x: border field %u, reduction %u\n", row.name, words[0],
           words[1], words[2], words[3], words[2], reduction);
    require(words[2] == row.renderBorder, "dm125 the render sampler's fast border colour is not the descriptor's");
    require(reduction == row.reduction, "dm125 the render sampler's REDUCTION_MODE is not the descriptor's");
}

std::vector<std::vector<uint32_t>> computeSamplers;   // per dispatch: TEX_SAMP_1 of each sampler slot

void compute(id<MTLDevice> device, id<MTLLibrary> lib, const Row& row)
{
    const auto observe = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    observe(+[](const detail::MockDispatch& dispatch) { dm125Fixture::computeSamplers.push_back(dispatch.sampler_lods); });
    computeSamplers.clear();
    auto* spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                    width:4 height:4 mipmapped:NO];
    auto texture = [device newTextureWithDescriptor:spec];
    auto result = [device newBufferWithLength:16 options:shared];
    auto sampler = [device newSamplerStateWithDescriptor:descriptor(row)];
    require(texture && result && sampler, "dm125 compute resources");
    const auto pipeline = dm08Fixture::pipelineFor(device, lib, "dm08_sample");
    auto command = [[device newCommandQueue] commandBuffer];
    auto encoder = [command computeCommandEncoder];
    require(encoder != nil, "dm125 compute encoder");
    [encoder setComputePipelineState:pipeline];
    [encoder setTexture:texture atIndex:0];
    [encoder setBuffer:result offset:0 atIndex:0];
    [encoder setSamplerState:sampler atIndex:0];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    observe(nullptr);
    require(command.status == MTLCommandBufferStatusCompleted && !command.error, "dm125 the dispatch did not complete");
    require(computeSamplers.size() == 1 && computeSamplers[0].size() == 1, "dm125 one dispatch with one sampler slot");
    const auto word = computeSamplers[0][0];
    printf("dm-125 compute %-35s TEX_SAMP_1 %08x: reduction %u\n", row.name, word, (word >> 24) & 3);
    require(((word >> 24) & 3) == row.reduction, "dm125 the compute sampler's REDUCTION_MODE is not the descriptor's");
}

} // namespace dm125Fixture

static void dm125(id<MTLDevice> device, char** argv)
{
    if (@available(macOS 26.0, *)) {
    } else {
        puts("dm-125: MTLSamplerDescriptor.reductionMode needs macOS 26; skipped");
        return;
    }
    auto shaders = library(device, argv[2]);
    NSError* error = nil;
    auto kernels = [device newLibraryWithSource:@(dm08Fixture::source) options:nil error:&error];
    require(shaders && kernels, error.localizedDescription.UTF8String ?: "dm125 libraries");
    for (const auto& row : dm125Fixture::rows) {
        dm125Fixture::render(device, shaders, row);
        dm125Fixture::compute(device, kernels, row);
    }
    printf("dm-125: %zu sampler descriptors map border colour and reduction into the render and compute words\n",
           dm125Fixture::rows.size());
}
