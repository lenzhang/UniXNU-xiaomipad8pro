/* SPDX-License-Identifier: MIT */
// dm-187: the Maps frame as the tablet ran it on 12-23 (Step 3.6.92 boot, pad2 mapsdiag direct.txt: 1393 Maps
// command buffers, 1364 of them with gpu_submissions=4 chunks=4 tile_transfer_bytes=629145600 merged_passes=0;
// the most frequent row draws=287 direct_index_draws=269). One command buffer, four render encoders on a
// 2048x1536 4x MSAA BGRA8 target with depth and stencil (unmerged they move the tablet's 629145600 tile bytes): clear->store, load->store, load->store and a drawless
// load->resolve. Every encoder updates the pass fence after its fragment stage just before it ends, as
// VectorKit's ggl::MetalDeviceContextPass destructor does (the call the tablet's sample shows), and the draws
// bind vertex and uniform buffers and a sampled texture, none of them on the attachments' storage.
//
// The frame must reach the GPU as one render pass (the 92 rule ended a pass at any fence update, so it never
// merged). The same frame with each later pass waiting for a fence another command buffer updated stays four
// passes, which gives the unmerged tile traffic in the same run; test-bundle-host.sh reads both command buffers'
// statistics lines (PIANO_METAL_DIRECT_STATS=1) and checks the pass-end reasons and tile bytes.

static void dm187(id<MTLDevice> device, char** argv)
{
    constexpr NSUInteger width = 2048, height = 1536;
    auto shaders = library(device, argv[2]);
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, true, true, false,
                                   MTLPixelFormatDepth32Float_Stencil8);
    auto queue = [device newCommandQueue];
    require(pipeline && queue, "dm187 pipeline and queue");
    const auto texture = [&](MTLPixelFormat format, NSUInteger w, NSUInteger h, NSUInteger samples,
                             MTLTextureUsage usage) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
        desc.textureType = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
        desc.sampleCount = samples;
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = usage;
        id<MTLTexture> result = [device newTextureWithDescriptor:desc];
        require(result != nil, "dm187 texture");
        return result;
    };
    auto color = texture(MTLPixelFormatBGRA8Unorm, width, height, 4, MTLTextureUsageRenderTarget);
    auto depth = texture(MTLPixelFormatDepth32Float_Stencil8, width, height, 4, MTLTextureUsageRenderTarget);
    auto drawable = texture(MTLPixelFormatBGRA8Unorm, width, height, 1, MTLTextureUsageRenderTarget);
    auto tile = texture(MTLPixelFormatBGRA8Unorm, 256, 256, 1, MTLTextureUsageShaderRead);
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    std::array<uint16_t, 3 * 64> triangles{};
    for (size_t i = 0; i < triangles.size(); ++i)
        triangles[i] = uint16_t(i % 3);
    auto index = [device newBufferWithBytes:triangles.data() length:sizeof(triangles) options:shared];
    auto uniforms = [device newBufferWithLength:4096 options:shared];
    auto fence = [device newFence];
    auto outside = [device newFence];
    auto scratch = [device newBufferWithLength:64 options:shared];
    require(sampler && vertex && index && uniforms && fence && outside && scratch, "dm187 resources");
    {
        // `outside` is updated by an earlier command buffer (only the unmerged frame waits for it).
        auto producer = [queue commandBuffer];
        auto blit = [producer blitCommandEncoder];
        [blit fillBuffer:scratch range:NSMakeRange(0, 64) value:1];
        [blit updateFence:outside];
        [blit endEncoding];
        finish(producer);
    }

    // Per pass: indexed and non-indexed draws, 269 + 18 = 287 in the frame; the resolve pass draws nothing.
    constexpr std::array<unsigned, 4> indexed{182, 60, 27, 0}, plain{18, 0, 0, 0};
    const auto frame = [&](bool waitOutside) {
        const auto before = readStats();
        auto cb = [queue commandBuffer];
        for (unsigned i = 0; i < 4; ++i) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            const auto load = i == 0 ? MTLLoadActionClear : MTLLoadActionLoad;
            pass.colorAttachments[0].texture = color;
            pass.colorAttachments[0].loadAction = load;
            pass.colorAttachments[0].storeAction = i == 3 ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
            if (i == 3)
                pass.colorAttachments[0].resolveTexture = drawable;
            pass.depthAttachment.texture = depth;
            pass.depthAttachment.loadAction = load;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            pass.depthAttachment.clearDepth = 1;
            pass.stencilAttachment.texture = depth;
            pass.stencilAttachment.loadAction = load;
            pass.stencilAttachment.storeAction = MTLStoreActionStore;
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            require(enc != nil, "dm187 render encoder");
            if (waitOutside && i)
                [enc waitForFence:outside beforeStages:MTLRenderStageVertex];
            [enc setRenderPipelineState:pipeline];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            for (unsigned d = 0; d < indexed[i] + plain[i]; ++d) {
                [enc setVertexBuffer:uniforms offset:(d % 64) * 64 atIndex:1];
                [enc setFragmentBuffer:uniforms offset:(d % 64) * 64 atIndex:0];
                [enc setFragmentTexture:tile atIndex:0];
                [enc setFragmentSamplerState:sampler atIndex:0];
                if (d < indexed[i])
                    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                                   indexBuffer:index indexBufferOffset:(d % 64) * 6 instanceCount:1 baseVertex:0
                                  baseInstance:0];
                else
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            // ggl::MetalDeviceContextPass::~MetalDeviceContextPass: the pass fence, then endEncoding.
            [enc updateFence:fence afterStages:MTLRenderStageFragment];
            [enc endEncoding];
        }
        finish(cb);
        require(cb.status == MTLCommandBufferStatusCompleted, "dm187 the Maps frame completed");
        return readStats().renders - before.renders;
    };

    const auto merged = frame(false);
    std::printf("dm-187: Maps frame (fence update in every pass) reached the GPU as %u render pass(es)\n",
                unsigned(merged));
    require(merged == 1, "dm187 the tablet's Maps frame, a fence update in every pass, is one GPU pass");
    const auto unmerged = frame(true);
    std::printf("dm-187: the same frame waiting for another command buffer's fence: %u render passes\n",
                unsigned(unmerged));
    require(unmerged == 4, "dm187 a wait for another command buffer's fence in each later pass keeps four passes");
}
