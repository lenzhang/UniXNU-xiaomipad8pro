/* SPDX-License-Identifier: MIT */
// dm-121: render pass merging. VectorKit (Maps) encodes a frame as four render encoders on one
// 4x MSAA target: clear->store, two load->store passes and a drawless load->resolve pass. With
// nothing recorded between them they reach the GPU as one render pass. A blit, an event, a fence,
// a later clear or a replayed read of the attachment keeps the boundary, and an index buffer the
// client rewrites after encoding and before commit still draws what it holds at commit.

static void dm121(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto msaa = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, true, true, false);
    auto textured = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    auto queue = [device newCommandQueue];
    require(msaa && textured && queue, "dm121 pipelines and queue");
    const auto texture = [&](MTLPixelFormat format, NSUInteger samples, MTLTextureUsage usage) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:256 height:192
                                                                    mipmapped:NO];
        desc.textureType = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
        desc.sampleCount = samples;
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = usage;
        id<MTLTexture> result = [device newTextureWithDescriptor:desc];
        require(result != nil, "dm121 texture");
        return result;
    };
    auto color = texture(MTLPixelFormatBGRA8Unorm, 4, MTLTextureUsageRenderTarget);
    auto depth = texture(MTLPixelFormatDepth32Float, 4, MTLTextureUsageRenderTarget);
    auto resolved = texture(MTLPixelFormatBGRA8Unorm, 1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    const std::array<uint16_t, 3> invalid{9999, 9999, 9999};
    auto index = [device newBufferWithBytes:indices.data() length:sizeof(indices) options:shared];
    auto scratch = [device newBufferWithLength:64 options:shared];
    auto event = [device newSharedEvent];
    auto fence = [device newFence];
    require(vertex && index && scratch && event && fence, "dm121 resources");

    struct Frame {
        unsigned clearAt = 0;      // the pass that clears (0: only the first)
        bool indexed = false;      // indexed draws from `index`
        void (^between)(id<MTLCommandBuffer>, unsigned) = nil;
        void (^inside)(id<MTLRenderCommandEncoder>, unsigned) = nil;
        void (^beforeCommit)(void) = nil;
    };
    unsigned tilePackets = 0;
    const auto run = [&](const Frame& f) {
        const auto before = readStats();
        auto cb = [queue commandBuffer];
        const unsigned draws[] = {3, 2, 1, 0};
        for (unsigned i = 0; i < 4; ++i) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            const auto load = i == 0 || i == f.clearAt ? MTLLoadActionClear : MTLLoadActionLoad;
            pass.colorAttachments[0].texture = color;
            pass.colorAttachments[0].loadAction = load;
            pass.colorAttachments[0].storeAction = i == 3 ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
            if (i == 3)
                pass.colorAttachments[0].resolveTexture = resolved;
            pass.depthAttachment.texture = depth;
            pass.depthAttachment.loadAction = load;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            pass.depthAttachment.clearDepth = 1;
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            require(enc != nil, "dm121 render encoder");
            [enc setRenderPipelineState:msaa];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            if (f.inside)
                f.inside(enc, i);
            for (unsigned d = 0; d < draws[i]; ++d) {
                if (f.indexed)
                    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                                   indexBuffer:index indexBufferOffset:0];
                else
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [enc endEncoding];
            if (f.between && i < 3)
                f.between(cb, i);
        }
        if (f.beforeCommit)
            f.beforeCommit();
        finish(cb);
        const auto after = readStats();
        // The mock counts a draw packet per GMEM tile it replays; the target and the six draws
        // are the same in every frame, so merged or not the count is the same multiple of six.
        const unsigned packets = after.draws - before.draws;
        if (!tilePackets)
            tilePackets = packets;
        require(packets && packets % 6 == 0 && packets == tilePackets, "dm121 every draw reaches the GPU");
        return after.renders - before.renders;
    };

    require(run({}) == 1, "dm121 a Maps frame of four render encoders is one GPU pass");
    require(run({.clearAt = 2}) == 2, "dm121 a later clear starts a new GPU pass");
    require(run({.between = ^(id<MTLCommandBuffer> cb, unsigned i) {
                if (i != 1)
                    return;
                auto blit = [cb blitCommandEncoder];
                [blit fillBuffer:scratch range:NSMakeRange(0, 64) value:1];
                [blit endEncoding];
            }}) == 2, "dm121 a blit between passes keeps the boundary");
    require(run({.between = ^(id<MTLCommandBuffer> cb, unsigned i) {
                if (i == 1)
                    [cb encodeSignalEvent:event value:1];
            }}) == 2, "dm121 an event between passes keeps the boundary");
    // The pass that updates the fence and the pass after it keep their own boundaries.
    require(run({.inside = ^(id<MTLRenderCommandEncoder> enc, unsigned i) {
                if (i == 1)
                    [enc updateFence:fence afterStages:MTLRenderStageFragment];
            }}) == 3, "dm121 a fence keeps the boundaries around its pass");
    // Rewritten after encoding, before commit: the draws read what the buffer holds at commit.
    std::memcpy(index.contents, invalid.data(), sizeof(invalid));
    require(run({.indexed = true, .beforeCommit = ^{
                std::memcpy(index.contents, indices.data(), sizeof(indices));
            }}) == 1, "dm121 indices rewritten before commit merge and draw");

    // A single-sample target sampled by the later pass: the replay reads attachment memory, so the
    // earlier pass ends first; without the read the two passes merge.
    auto single = texture(MTLPixelFormatBGRA8Unorm, 1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    const std::array<float, 4> offset{0, 0, 0, 0};
    const auto pair = [&](bool sample) {
        const auto before = readStats();
        auto cb = [queue commandBuffer];
        for (unsigned i = 0; i < 2; ++i) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = single;
            pass.colorAttachments[0].loadAction = i ? MTLLoadActionLoad : MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            [enc setRenderPipelineState:textured];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            [enc setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
            [enc setFragmentTexture:sample && i ? single : resolved atIndex:0];
            [enc setFragmentSamplerState:sampler atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        finish(cb);
        return readStats().renders - before.renders;
    };
    require(pair(false) == 1, "dm121 two single-sample passes merge");
    require(pair(true) == 2, "dm121 a pass that samples its attachment keeps the boundary");
}
