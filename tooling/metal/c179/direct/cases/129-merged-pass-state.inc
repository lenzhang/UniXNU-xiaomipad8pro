/* SPDX-License-Identifier: MIT */
// dm-129: the per-command-buffer recording arena and the draw-state groups across a merged render pass (W-140).
//
// One command buffer of four render encoders on one target with nothing between them reaches the GPU as one
// pass (dm-126). Its draws are recorded by four encoders into the command buffer's one arena and lowered as one
// stream per IB, so the state groups (pipeline statics, ROP) carry across the encoder boundaries: equal state
// after a boundary is not rebuilt, a changed pipeline, blend colour, scissor, viewport, cull mode, depth bias or
// stencil reference after one is. Then one command buffer per pass-end reason (DirectPassEnd: last, task, fence,
// reads, targets, refused, closed), each with state changed across its boundary.
// Each command buffer has its own draw count, so test-bundle-host.sh finds its statistics line
// (PIANO_METAL_DIRECT_STATS) and checks its GPU passes, merges and pass-end reasons. The stream itself is
// compared with the base build's by the IB-tree dump (PIANO_PHASE3_HOST_IB_TREE_OUT, tools/ib_tree_diff.py).

static void dm129(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto plain = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto masked = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false, MTLPixelFormatInvalid,
                                 MTLColorWriteMaskRed | MTLColorWriteMaskAlpha);
    auto textured = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    auto queue = [device newCommandQueue];
    require(plain && masked && textured && queue, "dm129 pipelines and queue");
    const auto texture = [&](MTLTextureUsage usage) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:128
                                                                       height:96 mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = usage;
        id<MTLTexture> result = [device newTextureWithDescriptor:desc];
        require(result != nil, "dm129 texture");
        return result;
    };
    auto target = texture(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    auto other = texture(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    auto sampled = texture(MTLTextureUsageShaderRead);
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto index = [device newBufferWithBytes:indices.data() length:sizeof(indices) options:shared];
    auto scratch = [device newBufferWithLength:64 options:shared];
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    auto outside = [device newFence];
    require(vertex && index && scratch && sampler && outside, "dm129 resources");
    {
        // `outside` is updated by an earlier command buffer: waiting for it ends the pass before the waiting one.
        auto producer = [queue commandBuffer];
        auto blit = [producer blitCommandEncoder];
        [blit fillBuffer:scratch range:NSMakeRange(0, 64) value:3];
        [blit updateFence:outside];
        [blit endEncoding];
        finish(producer);
    }
    const std::array<float, 4> offset{0, 0, 0, 0};

    // The state an encoder sets, by kind (0, 1, 2, 3): plain, plain again, textured with blend colour and
    // another scissor, masked with cull, depth bias, stencil reference and another viewport.
    const auto state = [&](id<MTLRenderCommandEncoder> enc, unsigned kind) {
        [enc setVertexBuffer:vertex offset:0 atIndex:0];
        if (kind == 2) {
            [enc setRenderPipelineState:textured];
            [enc setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
            [enc setFragmentTexture:sampled atIndex:0];
            [enc setFragmentSamplerState:sampler atIndex:0];
            [enc setBlendColorRed:0.25f green:0.5f blue:0.75f alpha:1];
            [enc setScissorRect:MTLScissorRect{8, 8, 64, 48}];
        } else if (kind == 3) {
            [enc setRenderPipelineState:masked];
            [enc setCullMode:MTLCullModeBack];
            [enc setFrontFacingWinding:MTLWindingCounterClockwise];
            [enc setDepthBias:1 slopeScale:2 clamp:0];
            [enc setStencilReferenceValue:7];
            [enc setViewport:MTLViewport{4, 4, 96, 64, 0, 1}];
        } else {
            [enc setRenderPipelineState:plain];
            [enc setViewport:MTLViewport{0, 0, 128, 96, 0, 1}];
        }
    };
    const auto draw = [&](id<MTLRenderCommandEncoder> enc, unsigned direct, unsigned indexed) {
        for (unsigned d = 0; d < direct; ++d)
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        for (unsigned d = 0; d < indexed; ++d)
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                           indexBuffer:index indexBufferOffset:0];
    };
    struct Encoder {
        unsigned kind = 0, direct = 1, indexed = 0;
        id<MTLTexture> color = nil;   // nil: `target`
        bool sampleTarget = false;    // the textured state samples the attachment (DirectPassEnd::reads)
        bool waitOutside = false;     // waits for `outside` before its draws (DirectPassEnd::fence)
        bool leadingBarrier = false;  // a barrier before its first draw (DirectPassEnd::refused)
        bool trailingBarrier = false; // a barrier after its last draw (DirectPassEnd::closed)
    };
    const auto run = [&](std::initializer_list<Encoder> encoders, bool blitBetween = false) {
        const auto before = readStats();
        auto cb = [queue commandBuffer];
        unsigned i = 0;
        for (const auto& e : encoders) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = e.color ?: target;
            pass.colorAttachments[0].loadAction = i ? MTLLoadActionLoad : MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            require(enc != nil, "dm129 render encoder");
            state(enc, e.kind);
            if (e.sampleTarget)
                [enc setFragmentTexture:target atIndex:0];
            if (e.waitOutside)
                [enc waitForFence:outside beforeStages:MTLRenderStageVertex];
            if (e.leadingBarrier)
                [enc memoryBarrierWithScope:MTLBarrierScopeBuffers afterStages:MTLRenderStageFragment
                               beforeStages:MTLRenderStageVertex];
            draw(enc, e.direct, e.indexed);
            if (e.trailingBarrier)
                [enc memoryBarrierWithScope:MTLBarrierScopeBuffers afterStages:MTLRenderStageFragment
                               beforeStages:MTLRenderStageVertex];
            [enc endEncoding];
            if (blitBetween && i == 0) {
                auto blit = [cb blitCommandEncoder];
                [blit fillBuffer:scratch range:NSMakeRange(0, 64) value:1];
                [blit endEncoding];
            }
            ++i;
        }
        finish(cb);
        return readStats().renders - before.renders;
    };

    // 4 encoders, 11 draws: equal state across the first boundary, every group changed across the next two.
    require(run({{.kind = 0, .direct = 2, .indexed = 2}, {.kind = 1, .direct = 1}, {.kind = 2, .direct = 2},
                 {.kind = 3, .direct = 1, .indexed = 3}}) == 1,
            "dm129 four encoders with state changed across their boundaries are one GPU pass");
    // The same frame again, from a warm arena (its first chunk sized from the last one).
    require(run({{.kind = 0, .direct = 2, .indexed = 2}, {.kind = 1, .direct = 1}, {.kind = 2, .direct = 2},
                 {.kind = 3, .direct = 1, .indexed = 3}}) == 1,
            "dm129 the repeated frame is one GPU pass");
    // One command buffer per pass-end reason; the draw counts (12 .. 17) name the statistics lines.
    require(run({{.kind = 3, .direct = 6}, {.kind = 2, .direct = 6}}, true) == 2, "dm129 task: a blit keeps the boundary");
    require(run({{.kind = 2, .direct = 6}, {.kind = 3, .direct = 6, .indexed = 1, .waitOutside = true}}) == 2,
            "dm129 fence: a wait for another command buffer's fence ends the pass before it");
    require(run({{.kind = 0, .direct = 7}, {.kind = 2, .direct = 7, .sampleTarget = true}}) == 2,
            "dm129 reads: a pass that samples its attachment keeps the boundary");
    require(run({{.kind = 3, .direct = 7}, {.kind = 0, .direct = 7, .indexed = 1, .color = other}}) == 2,
            "dm129 targets: another target keeps the boundary");
    require(run({{.kind = 0, .direct = 8}, {.kind = 3, .direct = 8, .leadingBarrier = true}}) == 2,
            "dm129 refused: a leading barrier keeps the boundary");
    require(run({{.kind = 2, .direct = 8, .trailingBarrier = true}, {.kind = 0, .direct = 9}}) == 2,
            "dm129 closed: a trailing barrier closes the pass");
    puts("dm-129-merged-pass-state: 1 merged frame of 4 encoders twice, 6 pass-end reasons, state changed across every boundary");
}
