/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/metal/conformance/cases/
// Raster.mm (raster.viewport-array), adapted to read the recorded packets. The complete licence is
// tooling/conformance/direct-metal/LICENSE.
//
// setViewports:count: with a vertex function that names its viewport ([[viewport_array_index]]): each of the sixteen
// has to be programmed with its own scissor rectangle, and the vertex stage has to hand its index over.
namespace viewportArrays {

const char* const kSource =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct Out { float4 position [[position]]; uint viewport [[viewport_array_index]]; float which [[flat]]; };\n"
    "vertex Out placed(uint i [[vertex_id]], uint n [[instance_id]]) {\n"
    "    return {float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1), n, float(n)}; }\n"
    "fragment float4 told(Out in [[stage_in]]) { return float4(in.which, in.viewport, 0, 1); }\n";

// The number of failures.
unsigned run(id<MTLDevice> device)
{
    using glMixed::check;
    constexpr unsigned kViews = 16, kSize = 64;
    unsigned failures = 0;
    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:@(kSource) options:nil error:&error];
    auto* pipelineDescriptor = [MTLRenderPipelineDescriptor new];
    pipelineDescriptor.vertexFunction = [library newFunctionWithName:@"placed"];
    pipelineDescriptor.fragmentFunction = [library newFunctionWithName:@"told"];
    pipelineDescriptor.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
    pipelineDescriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pipelineDescriptor error:&error];
    require(pipeline != nil, "viewport-arrays: pipeline");
    auto* targetDescriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                width:kSize height:kSize mipmapped:NO];
    targetDescriptor.usage = MTLTextureUsageRenderTarget;
    targetDescriptor.storageMode = MTLStorageModePrivate;
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = [device newTextureWithDescriptor:targetDescriptor];
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    std::array<MTLViewport, kViews> views;
    std::array<MTLScissorRect, kViews> rects;
    for (NSUInteger i = 0; i < kViews; ++i) {
        views[i] = {double(i % 4 * 16), double(i / 4 * 16), 16, 16, 0, 1};
        rects[i] = {i % 4 * 16 + 1, i / 4 * 16, 15, 16 - i};
    }

    const size_t start = glMixed::recorded();
    id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:pipeline];
    const auto draw = [&] {
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:kViews];
    };
    [encoder setViewports:views.data() count:kViews];
    [encoder setScissorRects:rects.data() count:kViews];
    draw();
    [encoder setScissorRect:{0, 0, kSize, kSize}]; // Metal's rectangle of a viewport without one: the whole target
    draw();
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    check(commands.status == MTLCommandBufferStatusCompleted && !commands.error, "sixteen viewports draw", failures);

    const glMixed::Walk walk(start);
    bool transforms = walk.draws.size() == 2, scissors = transforms, whole = transforms, handed = transforms;
    const auto word = [&](unsigned at, uint32_t address) {
        const auto found = walk.draws[at].at.find(address);
        return found == walk.draws[at].at.end() ? ~0u : found->second;
    };
    for (unsigned i = 0; walk.draws.size() == 2 && i < kViews; ++i) {
        const uint32_t x = i % 4 * 16, y = i / 4 * 16, last = 16 - i;
        for (unsigned at = 0; at < 2; ++at)
            transforms = transforms && std::bit_cast<float>(word(at, 0x82d0 + 6 * i)) == x + 8 && // GRAS_CL_VIEWPORT[i]
                         std::bit_cast<float>(word(at, 0x82d2 + 6 * i)) == y + 8 &&
                         word(at, 0x8270 + 2 * i) == (x | y << 16) &&                  // GRAS_SC_VIEWPORT_SCISSOR[i]
                         word(at, 0x8271 + 2 * i) == ((x + 15) | (y + 15) << 16) &&
                         std::bit_cast<float>(word(at, 0x80c1 + 2 * i)) == 1 &&        // GRAS_CL_VIEWPORT_ZCLAMP[i].MAX
                         std::bit_cast<float>(word(at, 0x88c0 + i)) == 1;              // RB_VIEWPORT_ZCLAMP_MAX[i]
        scissors = scissors && word(0, 0x8240 + 2 * i) == (x + 1 | y << 16) &&         // GRAS_SC_SCREEN_SCISSOR[i]
                   word(0, 0x8241 + 2 * i) == ((x + 15) | (y + last - 1) << 16);
        whole = whole && word(1, 0x8240 + 2 * i) == (x | y << 16) && word(1, 0x8241 + 2 * i) == ((x + 15) | (y + 15) << 16);
    }
    for (const auto& one : walk.draws)
        handed = handed && (one.reg(0x930a) >> 8 & 0xff) != 0xff; // VPC_VS_SIV_CNTL.VIEWLOC
    check(handed, "the vertex function hands its viewport over", failures);
    check(transforms, "each viewport has its own transform and depth range", failures);
    check(scissors, "and its own scissor rectangle", failures);
    check(whole, "a viewport without a rectangle shows whole", failures);
    printf("viewport-arrays: %u failure(s)\n", failures);
    return failures;
}

} // namespace viewportArrays
