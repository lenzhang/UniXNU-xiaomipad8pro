/* SPDX-License-Identifier: MIT */
// dm-195: patch draws through the Metal objects. A pipeline of a [[patch(...)]] vertex function, the
// factor buffer (CPU-written, and written by a blit of the same command buffer), the four draws of the
// drawPatches: family with their buffers, reflection of the function, vertex amplification, and the
// refusals: a draw of the other kind, malformed state, a misaligned or short indirect record.

namespace dm195Fixture {

struct PatchPacket {
    uint32_t opcode = 0, initiator = 0, subdraw = 0;
    uint32_t count = 0, instances = 0, first = 0, baseInstance = 0;
    uint64_t arguments = 0;
};

std::vector<PatchPacket> draws(size_t start)
{
    std::vector<PatchPacket> result;
    const auto records = dm05Fixture::readTrace();
    for (size_t r = start; r < records.size(); ++r) {
        if (records[r].meta.kind != uint32_t(DMTraceKind::ib))
            continue;
        std::vector<uint32_t> words(records[r].data.size() / 4);
        if (!words.empty())
            std::memcpy(words.data(), records[r].data.data(), words.size() * 4);
        std::map<uint32_t, uint32_t> regs;
        uint32_t subdraw = 0;
        for (size_t i = 0; i < words.size();) {
            const bool registers = pkt_is_type4(words[i]);
            require(registers || pkt_is_type7(words[i]), "dm195 PM4 packet");
            const size_t count = registers ? type4_pkt_size(words[i]) : type7_pkt_size(words[i]);
            require(i + 1 + count <= words.size(), "dm195 truncated PM4 packet");
            const auto* data = &words[i + 1];
            if (registers) {
                for (size_t j = 0; j < count; ++j)
                    regs[type4_pkt_offset(words[i]) + uint32_t(j)] = data[j];
            } else if (const auto opcode = cp_type7_opcode(words[i]); opcode == CP_SET_SUBDRAW_SIZE) {
                subdraw = data[0];
            } else if (opcode == CP_DRAW_INDX_OFFSET) {
                result.push_back({opcode, data[0], std::exchange(subdraw, 0u), data[2], data[1],
                                  regs[REG_A6XX_VFD_INDEX_OFFSET], regs[REG_A6XX_VFD_INSTANCE_START_OFFSET], 0});
            } else if (opcode == CP_DRAW_INDIRECT_MULTI) {
                result.push_back({opcode, data[0], std::exchange(subdraw, 0u), 0, 0, 0, 0,
                                  data[3] | uint64_t(data[4]) << 32});
            }
            i += 1 + count;
        }
    }
    return result;
}

bool patches(const PatchPacket& packet) { return packet.initiator >> 17 & 1 && packet.subdraw; }

} // namespace dm195Fixture

static void dm195(id<MTLDevice> device, char** argv)
{
    using namespace dm195Fixture;
    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];

    // What an app reads from the function before it writes its pipeline state.
    auto triangle = [shaders newFunctionWithName:@"patch_triangle_vs"];
    auto quad = [shaders newFunctionWithName:@"patch_quad_vs"];
    auto plainFunction = [shaders newFunctionWithName:@"mesh_vs"];
    require(triangle.patchType == MTLPatchTypeTriangle && triangle.patchControlPointCount == 3 &&
            quad.patchType == MTLPatchTypeQuad && quad.patchControlPointCount == 4 &&
            plainFunction.patchType == MTLPatchTypeNone, "dm195 the functions' patch types");
    unsigned perPatch = 0, perControlPoint = 0;
    for (MTLVertexAttribute* attribute in triangle.vertexAttributes) {
        perPatch += attribute.isPatchData;
        perControlPoint += attribute.isPatchControlPointData;
    }
    require(perPatch == 1 && perControlPoint == 2, "dm195 per-patch and per-control-point attributes");

    const auto descriptor = [&](NSString* vertexName, NSString* fragmentName) {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [shaders newFunctionWithName:vertexName];
        desc.fragmentFunction = [shaders newFunctionWithName:fragmentName];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        auto* vertex = [MTLVertexDescriptor new];
        vertex.attributes[0].format = MTLVertexFormatFloat4;
        vertex.attributes[3].format = MTLVertexFormatFloat2;
        vertex.attributes[3].offset = 16;
        vertex.layouts[0].stride = sizeof(Vertex);
        if ([vertexName hasPrefix:@"patch_"]) {
            vertex.attributes[1].format = MTLVertexFormatFloat2;
            vertex.attributes[1].bufferIndex = 1;
            vertex.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
            vertex.layouts[1].stride = 8;
            vertex.layouts[1].stepFunction = MTLVertexStepFunctionPerPatch;
            desc.maxTessellationFactor = 64;
            desc.tessellationPartitionMode = MTLTessellationPartitionModeFractionalEven;
            desc.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerPatchAndPerInstance;
            desc.tessellationOutputWindingOrder = MTLWindingCounterClockwise;
            desc.tessellationControlPointIndexType = MTLTessellationControlPointIndexTypeUInt16;
            desc.tessellationFactorScaleEnabled = YES;
        }
        desc.vertexDescriptor = vertex;
        return desc;
    };
    const auto create = [&](MTLRenderPipelineDescriptor* desc) {
        NSError* error = nil;
        MTLRenderPipelineReflection* reflection = nil;
        auto pipeline = [device newRenderPipelineStateWithDescriptor:desc options:MTLPipelineOptionArgumentInfo
                                                          reflection:&reflection error:&error];
        require(pipeline != nil, error.localizedDescription.UTF8String ?: "dm195 pipeline");
        require(reflection != nil, "dm195 a patch pipeline has reflection");
        return pipeline;
    };
    auto trianglePipeline = create(descriptor(@"patch_triangle_vs", @"flat_fs"));
    auto quadPipeline = create(descriptor(@"patch_quad_vs", @"flat_fs"));
    auto plainPipeline = create(descriptor(@"mesh_vs", @"flat_fs"));

    const auto refusedPipeline = [&](const char* what, void (^change)(MTLRenderPipelineDescriptor*)) {
        auto* desc = descriptor(@"patch_quad_vs", @"flat_fs");
        change(desc);
        NSError* error = nil;
        require(![device newRenderPipelineStateWithDescriptor:desc error:&error] && error, what);
    };
    refusedPipeline("dm195 an odd limit with even fractions", ^(MTLRenderPipelineDescriptor* desc) { desc.maxTessellationFactor = 7; });
    // The same descriptor state beside an ordinary vertex function is ignored.
    auto* ignored = descriptor(@"mesh_vs", @"flat_fs");
    ignored.maxTessellationFactor = 7;
    ignored.tessellationPartitionMode = MTLTessellationPartitionModeFractionalEven;
    create(ignored);

    auto* targetDescriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                               width:64 height:64 mipmapped:NO];
    targetDescriptor.storageMode = MTLStorageModePrivate;
    targetDescriptor.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:targetDescriptor];
    const auto makePass = [target] {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        return pass;
    };
    std::array<uint16_t, 48> factorWords;
    factorWords.fill(0x4400); // 4.0
    auto points = [device newBufferWithLength:64 * sizeof(Vertex) options:shared];
    auto offsets = [device newBufferWithLength:64 * 8 options:shared];
    auto factors = [device newBufferWithBytes:factorWords.data() length:sizeof(factorWords) options:shared];
    auto privateFactors = [device newBufferWithLength:sizeof(factorWords) options:MTLResourceStorageModePrivate];
    const std::array<uint32_t, 4> patchWords{3, 2, 1, 0};
    auto patchIndices = [device newBufferWithBytes:patchWords.data() length:sizeof(patchWords) options:shared];
    const std::array<uint16_t, 16> controlWords{0, 1, 2, 3};
    auto controlIndices = [device newBufferWithBytes:controlWords.data() length:sizeof(controlWords) options:shared];
    const std::array<MTLDrawPatchIndirectArguments, 2> records{{{0, 0, 0, 0}, {2, 3, 1, 5}}};
    auto arguments = [device newBufferWithBytes:records.data() length:sizeof(records) options:shared];
    const auto bind = [&](id<MTLRenderCommandEncoder> encoder, id<MTLRenderPipelineState> pipeline) {
        [encoder setRenderPipelineState:pipeline];
        [encoder setVertexBuffer:points offset:0 atIndex:0];
        [encoder setVertexBuffer:offsets offset:0 atIndex:1];
    };

    // The four draws, behind the blit that writes their factors, with a plain draw between them.
    {
        const size_t start = dm05Fixture::readTrace().size();
        @autoreleasepool {
            auto commands = [queue commandBuffer];
            auto blit = [commands blitCommandEncoder];
            [blit copyFromBuffer:factors sourceOffset:0 toBuffer:privateFactors destinationOffset:0 size:sizeof(factorWords)];
            [blit endEncoding];
            auto encoder = [commands renderCommandEncoderWithDescriptor:makePass()];
            bind(encoder, trianglePipeline);
            [encoder setTessellationFactorBuffer:privateFactors offset:8 instanceStride:32];
            [encoder setTessellationFactorScale:0.5f];
            [encoder drawPatches:3 patchStart:1 patchCount:2 patchIndexBuffer:nil patchIndexBufferOffset:0
                   instanceCount:3 baseInstance:5];
            [encoder drawPatches:3 patchIndexBuffer:patchIndices patchIndexBufferOffset:4 indirectBuffer:arguments
             indirectBufferOffset:sizeof(MTLDrawPatchIndirectArguments)];
            [encoder setRenderPipelineState:plainPipeline];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder setRenderPipelineState:quadPipeline];
            [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:0];
            [encoder drawIndexedPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:patchIndices patchIndexBufferOffset:0
                 controlPointIndexBuffer:controlIndices controlPointIndexBufferOffset:2 instanceCount:1 baseInstance:0];
            [encoder drawIndexedPatches:4 patchIndexBuffer:nil patchIndexBufferOffset:0
                 controlPointIndexBuffer:controlIndices controlPointIndexBufferOffset:0
                          indirectBuffer:arguments indirectBufferOffset:0];
            // No patches or instances: nothing is drawn.
            [encoder drawPatches:4 patchStart:0 patchCount:0 patchIndexBuffer:nil patchIndexBufferOffset:0
                   instanceCount:1 baseInstance:0];
            [encoder endEncoding];
            finish(commands);
        }
        const auto seen = draws(start);
        require(seen.size() == 5, "dm195 five draws");
        for (const size_t i : {0u, 1u, 3u, 4u})
            require(patches(seen[i]), "dm195 a patch draw states tessellation and a subdraw size");
        require(!(seen[2].initiator >> 17 & 1) && !seen[2].subdraw, "dm195 the plain draw between them has neither");
        require(seen[0].opcode == CP_DRAW_INDX_OFFSET && seen[0].count == 2 && seen[0].instances == 3 &&
                seen[0].first == 1 && seen[0].baseInstance == 5, "dm195 patch count, instances, patchStart, baseInstance");
        require(seen[1].opcode == CP_DRAW_INDIRECT_MULTI &&
                seen[1].arguments == arguments.gpuAddress + sizeof(MTLDrawPatchIndirectArguments) &&
                seen[4].arguments == arguments.gpuAddress, "dm195 the indirect records");
        require((seen[0].initiator >> 12 & 3) == 1 && (seen[3].initiator >> 12 & 3) == 0, "dm195 triangle and quad patches");
    }

    // Buffers that are absent or too short cull patches; they are not errors. The app may release its
    // factor buffer behind the draw.
    @autoreleasepool {
        auto commands = [queue commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:makePass()];
        bind(encoder, trianglePipeline);
        const auto one = [&] {
            [encoder drawPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0
                   instanceCount:1 baseInstance:0];
        };
        one();
        for (const NSUInteger offset : {NSUInteger(94), NSUInteger(96), NSUInteger(1) << 40}) {
            [encoder setTessellationFactorBuffer:factors offset:offset instanceStride:0];
            one();
        }
        @autoreleasepool {
            [encoder setTessellationFactorBuffer:[device newBufferWithLength:16 options:shared] offset:0 instanceStride:0];
            one();
            [encoder setTessellationFactorBuffer:nil offset:0 instanceStride:0];
        }
        [encoder drawIndexedPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:patchIndices
             patchIndexBufferOffset:sizeof(patchWords) controlPointIndexBuffer:controlIndices
             controlPointIndexBufferOffset:sizeof(controlWords) instanceCount:1 baseInstance:0];
        [encoder endEncoding];
        finish(commands);
    }

    // Two amplifications are two patch draws.
    {
        auto* desc = descriptor(@"patch_amplified_vs", @"amp_id_fs");
        desc.maxVertexAmplificationCount = 2;
        auto amplified = create(desc);
        const size_t start = dm05Fixture::readTrace().size();
        @autoreleasepool {
            auto commands = [queue commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:makePass()];
            bind(encoder, amplified);
            [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:0];
            const std::array<MTLVertexAmplificationViewMapping, 2> mappings{};
            [encoder setVertexAmplificationCount:2 viewMappings:mappings.data()];
            [encoder drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0
                   instanceCount:1 baseInstance:0];
            [encoder endEncoding];
            finish(commands);
        }
        const auto seen = draws(start);
        require(seen.size() == 2 && patches(seen[0]) && patches(seen[1]), "dm195 one patch draw per amplification");
    }

    // A refused draw fails its command buffer and reaches no hardware.
    const auto refused = [&](const char* what, id<MTLRenderPipelineState> pipeline, void (^draw)(id<MTLRenderCommandEncoder>)) {
        const size_t start = dm05Fixture::readTrace().size();
        @autoreleasepool {
            auto commands = [queue commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:makePass()];
            if (pipeline)
                bind(encoder, pipeline);
            [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:0];
            draw(encoder);
            [encoder endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            require(commands.status == MTLCommandBufferStatusError && commands.error, what);
        }
        require(draws(start).empty(), what);
    };
    void (^patch)(id<MTLRenderCommandEncoder>) = ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0
               instanceCount:1 baseInstance:0];
    };
    refused("dm195 patches without a pipeline", nil, patch);
    refused("dm195 patches with an ordinary pipeline", plainPipeline, patch);
    refused("dm195 primitives with a patch pipeline", trianglePipeline, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    for (const NSUInteger offset : {2ul, 2 * sizeof(MTLDrawPatchIndirectArguments) - 4})
        refused("dm195 a misaligned or short indirect record", trianglePipeline, ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder drawPatches:3 patchIndexBuffer:nil patchIndexBufferOffset:0 indirectBuffer:arguments
             indirectBufferOffset:offset];
        });

    // The encoder draws again behind the refusals.
    const size_t start = dm05Fixture::readTrace().size();
    @autoreleasepool {
        auto commands = [queue commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:makePass()];
        bind(encoder, trianglePipeline);
        [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:0];
        patch(encoder);
        [encoder endEncoding];
        finish(commands);
    }
    require(draws(start).size() == 1, "dm195 the queue did not recover");
    printf("dm-195: triangle and quad patches, direct and indirect, indexed, amplified, and their refusals\n");
}
