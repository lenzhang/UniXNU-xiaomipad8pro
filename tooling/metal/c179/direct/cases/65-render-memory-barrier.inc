/* SPDX-License-Identifier: MIT */

// Render and compute encoder memory barrier tests (APP-TOUR Step 25 Freeform +
// PencilKit/VFX/WeatherMaps/RenderBox):
//   1. NAMDirectRenderEncoder responds to memoryBarrierWithScope:afterStages:beforeStages:,
//      memoryBarrierWithResources:count:afterStages:beforeStages:, and textureBarrier
//      with zero missing-selector diagnostics.
//   2. Single-sample render pass executes multi-draw passes separated by
//      MTLBarrierScopeRenderTargets (PencilKit renderTargetBarrierForRenderEncoder:),
//      MTLBarrierScopeBuffers | MTLBarrierScopeTextures, memoryBarrierWithResources:,
//      textureBarrier, zero-scope/zero-count no-ops, and trailing pass barriers.
//   3. Indirect render command buffer (MTLIndirectRenderCommand setBarrier) replays
//      cleanly on a real NAMDirectRenderEncoder without missing-selector fallthrough.
//   4. 4x MSAA mandatory-GMEM render pass with intra-pass memoryBarrierWithScope:
//      succeeds without over-strict refusal.
//   5. Compute encoder memoryBarrierWithScope: and memoryBarrierWithResources:count:
//      execute cleanly and reject real hazards (null non-empty resource array,
//      foreign-device resource, and ended encoder).

namespace dm65Fixture {

constexpr const char* kBarrierMsl = R"metal(
#include <metal_stdlib>
using namespace metal;

struct QuadOut {
    float4 position [[position]];
    float2 uv;
};

vertex QuadOut dm65_quad_vs(uint vid [[vertex_id]])
{
    constexpr float2 pos[6] = {
        float2(-1.0f, -1.0f), float2( 1.0f, -1.0f), float2(-1.0f,  1.0f),
        float2(-1.0f,  1.0f), float2( 1.0f, -1.0f), float2( 1.0f,  1.0f),
    };
    constexpr float2 uv[6] = {
        float2(0.0f, 1.0f), float2(1.0f, 1.0f), float2(0.0f, 0.0f),
        float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(1.0f, 0.0f),
    };
    QuadOut out;
    out.position = float4(pos[vid], 0.0f, 1.0f);
    out.uv = uv[vid];
    return out;
}

fragment float4 dm65_solid_fs(QuadOut in [[stage_in]],
                              constant float4& color [[buffer(0)]])
{
    (void)in;
    return color;
}

fragment float4 dm65_write_buf_fs(QuadOut in [[stage_in]],
                                  device uint* outWords [[buffer(0)]],
                                  constant uint& value [[buffer(1)]])
{
    uint x = uint(in.position.x);
    uint y = uint(in.position.y);
    if (x == 0 && y == 0)
        outWords[0] = value;
    return float4(0.25f, 0.5f, 0.75f, 1.0f);
}

fragment float4 dm65_read_buf_tex_fs(QuadOut in [[stage_in]],
                                     const device uint* inWords [[buffer(0)]],
                                     texture2d<float> tex [[texture(0)]])
{
    constexpr sampler s(coord::normalized, filter::nearest);
    float4 sampled = tex.sample(s, in.uv);
    float scale = (inWords[0] == 0xCAFEBABEu) ? 1.0f : 0.0f;
    return float4(sampled.rgb * scale, 1.0f);
}

kernel void dm65_step_kernel(device uint* data [[buffer(0)]],
                             constant uint& addend [[buffer(1)]],
                             uint tid [[thread_position_in_grid]])
{
    if (tid < 16)
        data[tid] += addend;
}
)metal";

id<MTLLibrary> compileMsl(id<MTLDevice> device)
{
    NSError* err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@(kBarrierMsl) options:nil error:&err];
    require(lib != nil && err == nil,
            err ? err.localizedDescription.UTF8String : "dm65 compileMsl failed");
    return lib;
}

void expectCommandFailure(id<MTLCommandBuffer> cb, const char* label)
{
    [cb commit];
    [cb waitUntilCompleted];
    require(cb.status == MTLCommandBufferStatusError && cb.error != nil, label);
}

void runRenderSelectorAndSingleSampleBarriers(id<MTLDevice> device, id<MTLLibrary> lib)
{
    dm10Fixture::Diagnostics diagnostics;

    auto* solidDesc = [MTLRenderPipelineDescriptor new];
    solidDesc.label = @"dm65.solid";
    solidDesc.vertexFunction = [lib newFunctionWithName:@"dm65_quad_vs"];
    solidDesc.fragmentFunction = [lib newFunctionWithName:@"dm65_solid_fs"];
    solidDesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    solidDesc.colorAttachments[0].blendingEnabled = YES;
    solidDesc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
    solidDesc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
    solidDesc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    solidDesc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;

    NSError* err = nil;
    id<MTLRenderPipelineState> solidPso = [device newRenderPipelineStateWithDescriptor:solidDesc error:&err];
    require(solidPso != nil && err == nil, "dm65 solidPso");

    auto* writeDesc = [MTLRenderPipelineDescriptor new];
    writeDesc.label = @"dm65.write_buf";
    writeDesc.vertexFunction = [lib newFunctionWithName:@"dm65_quad_vs"];
    writeDesc.fragmentFunction = [lib newFunctionWithName:@"dm65_write_buf_fs"];
    writeDesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> writePso = [device newRenderPipelineStateWithDescriptor:writeDesc error:&err];
    require(writePso != nil && err == nil, "dm65 writePso");

    auto* readDesc = [MTLRenderPipelineDescriptor new];
    readDesc.label = @"dm65.read_buf_tex";
    readDesc.vertexFunction = [lib newFunctionWithName:@"dm65_quad_vs"];
    readDesc.fragmentFunction = [lib newFunctionWithName:@"dm65_read_buf_tex_fs"];
    readDesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> readPso = [device newRenderPipelineStateWithDescriptor:readDesc error:&err];
    require(readPso != nil && err == nil, "dm65 readPso");

    auto* rtDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                      width:16
                                                                     height:16
                                                                  mipmapped:NO];
    rtDesc.storageMode = MTLStorageModeShared;
    rtDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> target = [device newTextureWithDescriptor:rtDesc];
    require(target != nil, "dm65 target texture");

    auto* auxDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                       width:4
                                                                      height:4
                                                                   mipmapped:NO];
    auxDesc.storageMode = MTLStorageModeShared;
    auxDesc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> auxTex = [device newTextureWithDescriptor:auxDesc];
    require(auxTex != nil, "dm65 aux texture");
    uint32_t auxPixels[16];
    for (uint32_t& px : auxPixels)
        px = 0xFF204080u; // BGRA = (0x80, 0x40, 0x20, 0xFF) -> RGB = (0x20, 0x40, 0x80)
    [auxTex replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:auxPixels bytesPerRow:16];

    id<MTLBuffer> ssbo = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
    require(ssbo != nil, "dm65 ssbo");
    std::memset(ssbo.contents, 0, 64);

    const auto statsBefore = readStats();
    const size_t traceStart = dm05Fixture::readTrace().size();

    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    require(enc != nil, "dm65 render encoder");

    require([enc respondsToSelector:@selector(memoryBarrierWithScope:afterStages:beforeStages:)],
            "dm65 respondsToSelector memoryBarrierWithScope:afterStages:beforeStages:");
    require([enc respondsToSelector:@selector(memoryBarrierWithResources:count:afterStages:beforeStages:)],
            "dm65 respondsToSelector memoryBarrierWithResources:count:afterStages:beforeStages:");
    require([enc respondsToSelector:@selector(textureBarrier)],
            "dm65 respondsToSelector textureBarrier");

    // Zero-scope and zero-count barriers are valid no-ops.
    const id<MTLResource>* emptyResources = nullptr;
    [enc memoryBarrierWithScope:MTLBarrierScope(0)
                    afterStages:MTLRenderStageFragment
                   beforeStages:MTLRenderStageFragment];
    [enc memoryBarrierWithResources:emptyResources
                              count:0
                        afterStages:MTLRenderStageFragment
                       beforeStages:MTLRenderStageFragment];

    // Draw 0: write 0xCAFEBABE to ssbo[0] and render initial color.
    const uint32_t magic = 0xCAFEBABEu;
    [enc setRenderPipelineState:writePso];
    [enc setFragmentBuffer:ssbo offset:0 atIndex:0];
    [enc setFragmentBytes:&magic length:sizeof(magic) atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    // Barrier 1: resource-scoped barrier on ssbo + auxTex.
    const id<MTLResource> resources[2] = {ssbo, auxTex};
    [enc memoryBarrierWithResources:resources
                              count:2
                        afterStages:MTLRenderStageFragment
                       beforeStages:MTLRenderStageFragment];

    // Draw 1: read ssbo[0] and sample auxTex.
    [enc setRenderPipelineState:readPso];
    [enc setFragmentBuffer:ssbo offset:0 atIndex:0];
    [enc setFragmentTexture:auxTex atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    // Barrier 2: PencilKit/Freeform render-target barrier pattern + textureBarrier.
    [enc memoryBarrierWithScope:MTLBarrierScopeRenderTargets
                    afterStages:MTLRenderStageFragment
                   beforeStages:MTLRenderStageFragment];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [enc textureBarrier];
#pragma clang diagnostic pop

    // Draw 2: additive blend over prior color output.
    const simd_float4 addColor = {0.25f, 0.25f, 0.25f, 1.0f};
    [enc setRenderPipelineState:solidPso];
    [enc setFragmentBytes:&addColor length:sizeof(addColor) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    // Trailing barrier after the final draw in the pass.
    [enc memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeRenderTargets
                    afterStages:MTLRenderStageFragment
                   beforeStages:MTLRenderStageVertex | MTLRenderStageFragment];
    [enc endEncoding];
    finish(cb);

    const std::string missing = diagnostics.missingSelectors();
    require(missing.empty(), ("dm65 unexpected missing selector diagnostic: " + missing).c_str());

    const auto statsAfter = readStats();
    require(statsAfter.renders == statsBefore.renders + 1 &&
            statsAfter.draws == statsBefore.draws + 3 &&
            statsAfter.tiles == statsBefore.tiles,
            "dm65 single-sample render pass with barriers must retire 3 draws in SYSMEM");

    // Audit the captured child rendering IB PM4 stream: 2 intra-pass barriers
    // + 1 trailing barrier = 3 full MemoryBarrier sequences.
    const auto allRecords = dm05Fixture::readTrace();
    unsigned cleanColor = 0, cleanDepth = 0, invColor = 0, invDepth = 0, cacheClean = 0, cacheInv = 0, wfi = 0;
    for (size_t i = traceStart; i < allRecords.size(); ++i) {
        const auto& rec = allRecords[i];
        if (rec.meta.kind != uint32_t(DMTraceKind::ib) || rec.payload.flags != 0 ||
            rec.data.size() < sizeof(uint32_t) || rec.data.size() % sizeof(uint32_t) != 0)
            continue;
        std::vector<uint32_t> words(rec.data.size() / sizeof(uint32_t));
        std::memcpy(words.data(), rec.data.data(), rec.data.size());
        // Only inspect child IBs (primary IB starts with CP_THREAD_CONTROL).
        if (pkt_is_type7(words[0]) && cp_type7_opcode(words[0]) == CP_THREAD_CONTROL)
            continue;
        for (size_t at = 0; at < words.size();) {
            const uint32_t hdr = words[at++];
            const bool isReg = pkt_is_type4(hdr);
            if (!isReg && !pkt_is_type7(hdr))
                break;
            const uint32_t count = isReg ? type4_pkt_size(hdr) : type7_pkt_size(hdr);
            if (count > words.size() - at)
                break;
            if (!isReg) {
                const uint32_t op = cp_type7_opcode(hdr);
                if (op == CP_EVENT_WRITE7 && count >= 1) {
                    const unsigned ev = words[at] & 0xffu;
                    if (ev == CCU_CLEAN_COLOR) ++cleanColor;
                    if (ev == CCU_CLEAN_DEPTH) ++cleanDepth;
                    if (ev == CCU_INVALIDATE_COLOR) ++invColor;
                    if (ev == CCU_INVALIDATE_DEPTH) ++invDepth;
                    if (ev == CACHE_CLEAN) ++cacheClean;
                    if (ev == CACHE_INVALIDATE7) ++cacheInv;
                } else if (op == CP_WAIT_FOR_IDLE) {
                    ++wfi;
                }
            }
            at += count;
        }
    }
    require(cleanColor >= 3 && cleanDepth >= 3 && invColor >= 3 && invDepth >= 3 &&
            cacheClean >= 3 && cacheInv >= 3 && wfi >= 3,
            "dm65 child rendering IB missing expected A830 CCU+UCHE memory barrier PM4 packets");
}

void runIndirectRenderBarrierReplay(id<MTLDevice> device, id<MTLLibrary> lib)
{
    dm10Fixture::Diagnostics diagnostics;

    auto* psoDesc = [MTLRenderPipelineDescriptor new];
    psoDesc.label = @"dm65.icb.solid";
    psoDesc.vertexFunction = [lib newFunctionWithName:@"dm65_quad_vs"];
    psoDesc.fragmentFunction = [lib newFunctionWithName:@"dm65_solid_fs"];
    psoDesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    NSError* err = nil;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:psoDesc error:&err];
    require(pso != nil && err == nil, "dm65 icb pso");

    auto* icbDesc = [MTLIndirectCommandBufferDescriptor new];
    icbDesc.commandTypes = MTLIndirectCommandTypeDraw;
    icbDesc.inheritPipelineState = NO;
    icbDesc.inheritBuffers = NO;
    icbDesc.maxVertexBufferBindCount = 2;
    icbDesc.maxFragmentBufferBindCount = 2;
    id<MTLIndirectCommandBuffer> icb = [device newIndirectCommandBufferWithDescriptor:icbDesc
                                                                      maxCommandCount:2
                                                                              options:MTLResourceStorageModeShared];
    require(icb != nil, "dm65 icb");

    const simd_float4 c0 = {0.2f, 0.4f, 0.6f, 1.0f};
    const simd_float4 c1 = {0.8f, 0.1f, 0.3f, 1.0f};
    id<MTLBuffer> b0 = [device newBufferWithBytes:&c0 length:sizeof(c0) options:MTLResourceStorageModeShared];
    id<MTLBuffer> b1 = [device newBufferWithBytes:&c1 length:sizeof(c1) options:MTLResourceStorageModeShared];

    id<MTLIndirectRenderCommand> cmd0 = [icb indirectRenderCommandAtIndex:0];
    [cmd0 setRenderPipelineState:pso];
    [cmd0 setFragmentBuffer:b0 offset:0 atIndex:0];
    [cmd0 clearBarrier];
    [cmd0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:0];

    id<MTLIndirectRenderCommand> cmd1 = [icb indirectRenderCommandAtIndex:1];
    [cmd1 setRenderPipelineState:pso];
    [cmd1 setFragmentBuffer:b1 offset:0 atIndex:0];
    [cmd1 setBarrier];
    [cmd1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:0];

    auto* rtDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                      width:8
                                                                     height:8
                                                                  mipmapped:NO];
    rtDesc.storageMode = MTLStorageModeShared;
    rtDesc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> rt = [device newTextureWithDescriptor:rtDesc];

    const auto statsBefore = readStats();
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = rt;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    NSArray<HostIndirectDraw>* draws = [(id)icb directDrawsInRange:NSMakeRange(0, 2) indirectBuffer:nil offset:0];
    require(draws.count == 2, "dm65 icb directDrawsInRange");
    for (HostIndirectDraw draw in draws)
        draw(enc);
    [enc endEncoding];
    finish(cb);

    const std::string missing = diagnostics.missingSelectors();
    require(missing.empty(), ("dm65 ICB barrier replay emitted missing selector: " + missing).c_str());
    const auto statsAfter = readStats();
    require(statsAfter.renders == statsBefore.renders + 1 &&
            statsAfter.draws == statsBefore.draws + 2 &&
            statsAfter.tiles == statsBefore.tiles,
            "dm65 ICB barrier replay must retire 2 draws in SYSMEM");
}

void runMsaaMandatoryGmemBarriers(id<MTLDevice> device, id<MTLLibrary> lib)
{
    auto* psoDesc = [MTLRenderPipelineDescriptor new];
    psoDesc.label = @"dm65.msaa4";
    psoDesc.rasterSampleCount = 4;
    psoDesc.vertexFunction = [lib newFunctionWithName:@"dm65_quad_vs"];
    psoDesc.fragmentFunction = [lib newFunctionWithName:@"dm65_solid_fs"];
    psoDesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    NSError* err = nil;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:psoDesc error:&err];
    require(pso != nil && err == nil, "dm65 msaa4 pso");

    auto* msaaDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                        width:16
                                                                       height:16
                                                                    mipmapped:NO];
    msaaDesc.textureType = MTLTextureType2DMultisample;
    msaaDesc.sampleCount = 4;
    msaaDesc.storageMode = MTLStorageModePrivate;
    msaaDesc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> msaaTex = [device newTextureWithDescriptor:msaaDesc];
    require(msaaTex != nil, "dm65 msaa4 texture");

    auto* resolveDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                           width:16
                                                                          height:16
                                                                       mipmapped:NO];
    resolveDesc.storageMode = MTLStorageModeShared;
    resolveDesc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> resolveTex = [device newTextureWithDescriptor:resolveDesc];
    require(resolveTex != nil, "dm65 resolve texture");

    const auto statsBefore = readStats();
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = msaaTex;
    pass.colorAttachments[0].resolveTexture = resolveTex;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    const simd_float4 c0 = {0.1f, 0.2f, 0.3f, 1.0f};
    const simd_float4 c1 = {0.4f, 0.8f, 0.2f, 1.0f};
    [enc setRenderPipelineState:pso];
    [enc setFragmentBytes:&c0 length:sizeof(c0) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeRenderTargets
                    afterStages:MTLRenderStageFragment
                   beforeStages:MTLRenderStageVertex | MTLRenderStageFragment];
    [enc setFragmentBytes:&c1 length:sizeof(c1) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    finish(cb);
    const auto statsAfter = readStats();
    require(statsAfter.renders == statsBefore.renders + 1 &&
            statsAfter.draws >= statsBefore.draws + 2 &&
            statsAfter.tiles > statsBefore.tiles,
            "dm65 4x MSAA pass with barriers must retire in GMEM without refusal");
}

void runComputeBarriersAndHazardChecks(id<MTLDevice> device, id<MTLLibrary> lib)
{
    NSError* err = nil;
    id<MTLComputePipelineState> cpso =
        [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"dm65_step_kernel"] error:&err];
    require(cpso != nil && err == nil, "dm65 compute pso");

    id<MTLBuffer> buf = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
    std::memset(buf.contents, 0, 64);

    id<MTLCommandQueue> queue = [device newCommandQueue];
    {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
        require([enc respondsToSelector:@selector(memoryBarrierWithScope:)] &&
                [enc respondsToSelector:@selector(memoryBarrierWithResources:count:)],
                "dm65 compute barrier selectors");
        const uint32_t add1 = 5, add2 = 7;
        [enc setComputePipelineState:cpso];
        [enc setBuffer:buf offset:0 atIndex:0];
        [enc setBytes:&add1 length:sizeof(add1) atIndex:1];
        [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];

        [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
        const id<MTLResource> res[1] = {buf};
        const id<MTLResource>* emptyComputeResources = nullptr;
        [enc memoryBarrierWithResources:res count:1];
        [enc memoryBarrierWithResources:emptyComputeResources count:0];

        [enc setBytes:&add2 length:sizeof(add2) atIndex:1];
        [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
        [enc endEncoding];
        static std::string computeEvents;
        computeEvents.clear();
        auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
        callback(+[](const detail::MockDispatch& dispatch) {
            computeEvents += dispatch.dependency_barrier ? 'D' : dispatch.pipelined ? 'P' : 'S';
        });
        finish(cb);
        callback(nullptr);
        require(computeEvents.size() == 2 && computeEvents[1] == 'D',
                ("dm65 compute barrier did not emit dependency barrier: " + computeEvents).c_str());
    }

    // Hazard 1: null resource array with non-zero count on render encoder.
    auto* rtDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                      width:8
                                                                     height:8
                                                                  mipmapped:NO];
    rtDesc.storageMode = MTLStorageModeShared;
    rtDesc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> rt = [device newTextureWithDescriptor:rtDesc];
    {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = rt;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        const id<MTLResource>* nullResources = nullptr;
        [enc memoryBarrierWithResources:nullResources
                                  count:1
                            afterStages:MTLRenderStageFragment
                           beforeStages:MTLRenderStageFragment];
        [enc endEncoding];
        expectCommandFailure(cb, "dm65 render null resource pointer must fail command buffer");
    }

    // Hazard 2: null resource array with non-zero count on compute encoder.
    {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        const id<MTLResource>* nullResources = nullptr;
        [enc memoryBarrierWithResources:nullResources count:1];
        [enc endEncoding];
        expectCommandFailure(cb, "dm65 compute null resource pointer must fail command buffer");
    }

    // Hazard 3: foreign-device resource on render encoder.
    if (id<MTLDevice> apple = MTLCreateSystemDefaultDevice()) {
        id<MTLBuffer> foreign = [apple newBufferWithLength:64 options:MTLResourceStorageModeShared];
        if (foreign && foreign.device != device) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = rt;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
            const id<MTLResource> foreignList[1] = {foreign};
            [enc memoryBarrierWithResources:foreignList
                                      count:1
                                afterStages:MTLRenderStageFragment
                               beforeStages:MTLRenderStageFragment];
            [enc endEncoding];
            expectCommandFailure(cb, "dm65 render foreign resource must fail command buffer");
        }
    }

    // Hazard 4: barrier call after render encoder ended.
    {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = rt;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        [enc endEncoding];
        [enc memoryBarrierWithScope:MTLBarrierScopeRenderTargets
                        afterStages:MTLRenderStageFragment
                       beforeStages:MTLRenderStageFragment];
        expectCommandFailure(cb, "dm65 render barrier after endEncoding must fail command buffer");
    }
}

} // namespace dm65Fixture

static void dm65(id<MTLDevice> device, char** argv)
{
    (void)argv;
    id<MTLLibrary> lib = dm65Fixture::compileMsl(device);
    dm65Fixture::runRenderSelectorAndSingleSampleBarriers(device, lib);
    dm65Fixture::runIndirectRenderBarrierReplay(device, lib);
    dm65Fixture::runMsaaMandatoryGmemBarriers(device, lib);
    dm65Fixture::runComputeBarriersAndHazardChecks(device, lib);
    puts("dm65 render & compute memory barriers passed");
}
