/* SPDX-License-Identifier: MIT */
// dm-195: patch draws through the Metal objects. A pipeline of a [[patch(...)]] vertex function, the
// factor buffer (CPU-written, and written by a blit of the same command buffer), the four draws of the
// drawPatches: family with their buffers, reflection of the function, vertex amplification, and the
// refusals: a draw of the other kind, malformed state, a misaligned or short indirect record. Of each draw
// the case reads what the hull stage is told (buffers, stride, scale) and the pipeline's winding, spacing and
// step function; a missing factor buffer only culls, so nothing else would show one. A pass whose draws read
// the attachment's own storage as a patch input stays a pass of its own.

#include "gfx/DirectGraphicsCompiler.h"

namespace dm195Fixture {

struct PatchPacket {
    uint32_t opcode = 0, initiator = 0, subdraw = 0;
    uint32_t count = 0, instances = 0, first = 0, baseInstance = 0;
    uint64_t arguments = 0;
    std::map<uint32_t, uint32_t> regs;  // the registers at the draw
    std::vector<uint32_t> hull, domain; // the driver blocks of the hull stage and of the Metal vertex function
    std::vector<uint32_t> vertex;       // that of an ordinary draw's vertex function
};

// The draws of the submissions recorded since `start`, each with the state its command stream and the
// draw states it links to had set by then.
struct DrawReader {
    const std::vector<dm05Fixture::Record>& records;
    std::map<uint32_t, uint32_t> regs{};
    std::vector<uint32_t> hull{}, domain{}, vertex{};
    uint32_t subdraw = 0;
    std::vector<PatchPacket> result{};

    static std::vector<uint32_t> words(const dm05Fixture::Record& record)
    {
        std::vector<uint32_t> result(record.data.size() / 4);
        if (!result.empty())
            std::memcpy(result.data(), record.data.data(), result.size() * 4);
        return result;
    }
    void stream(size_t index)
    {
        const auto packets = words(records[index]);
        for (size_t i = 0; i < packets.size();) {
            const bool registers = pkt_is_type4(packets[i]);
            require(registers || pkt_is_type7(packets[i]), "dm195 PM4 packet");
            const size_t count = registers ? type4_pkt_size(packets[i]) : type7_pkt_size(packets[i]);
            require(i + 1 + count <= packets.size(), "dm195 truncated PM4 packet");
            const auto* data = &packets[i + 1];
            if (registers) {
                for (size_t j = 0; j < count; ++j)
                    regs[type4_pkt_offset(packets[i]) + uint32_t(j)] = data[j];
            } else if (const auto opcode = cp_type7_opcode(packets[i]); opcode == CP_SET_SUBDRAW_SIZE) {
                subdraw = data[0];
            } else if (opcode == CP_DRAW_INDX_OFFSET) {
                result.push_back({opcode, data[0], std::exchange(subdraw, 0u), data[2], data[1],
                                  regs[REG_A6XX_VFD_INDEX_OFFSET], regs[REG_A6XX_VFD_INSTANCE_START_OFFSET], 0, regs, hull, domain, vertex});
            } else if (opcode == CP_DRAW_INDIRECT_MULTI) {
                result.push_back({opcode, data[0], std::exchange(subdraw, 0u), 0, 0, 0, 0,
                                  data[3] | uint64_t(data[4]) << 32, regs, hull, domain, vertex});
            } else {
                const auto state = [&](a6xx_state_block block) {
                    return opcode == CP_LOAD_STATE6_GEOM &&
                           (data[0] & CP_LOAD_STATE6_0_STATE_BLOCK__MASK) == CP_LOAD_STATE6_0_STATE_BLOCK(block);
                };
                const bool hullState = state(SB6_HS_SHADER), domainState = state(SB6_DS_SHADER), vertexState = state(SB6_VS_SHADER);
                for (size_t r = index + 1; r < records.size() && records[r].meta.seq == records[index].meta.seq; ++r) {
                    if (records[r].payload.parent != index + 1 || records[r].payload.parentOffset != i * 4)
                        continue;
                    if (records[r].meta.kind == uint32_t(DMTraceKind::ib))
                        stream(r);
                    else if (hullState && records[r].meta.kind == uint32_t(DMTraceKind::upload) &&
                             records[r].data.size() >= (GFX_PUSH_START + 6) * 4)
                        hull = words(records[r]);
                    else if (domainState && records[r].meta.kind == uint32_t(DMTraceKind::upload) &&
                             records[r].data.size() > GFX_AMP_LAYER * 4)
                        domain = words(records[r]);
                    else if (vertexState && records[r].meta.kind == uint32_t(DMTraceKind::upload) &&
                             records[r].data.size() > GFX_AMP_LAYER * 4)
                        vertex = words(records[r]);
                }
            }
            i += 1 + count;
        }
    }
};

std::vector<PatchPacket> draws(size_t start)
{
    const auto records = dm05Fixture::readTrace();
    DrawReader reader{records};
    for (size_t r = start; r < records.size(); ++r)
        if (const auto parent = records[r].payload.parent; records[r].meta.kind == uint32_t(DMTraceKind::ib) && parent &&
            records[parent - 1].meta.kind == uint32_t(DMTraceKind::attempt))
            reader.stream(r);
    return std::move(reader.result);
}

// The hull stage's buffers (factors, patch indices, control point indices: where the word of their first
// element is, zero for none) and its words: the factors' offset in that word, the instance stride, the
// scale, the patch indices' offset and whether they are bound, the control point indices' offset.
bool hullReads(const PatchPacket& packet, std::array<uint64_t, 3> buffers, std::array<uint32_t, 6> words)
{
    if (packet.hull.size() < GFX_PUSH_START + words.size())
        return false;
    for (size_t i = 0; i < buffers.size(); ++i)
        if ((packet.hull[4 * i] | uint64_t(packet.hull[4 * i + 1]) << 32) != buffers[i])
            return false;
    return std::equal(words.begin(), words.end(), packet.hull.begin() + GFX_PUSH_START);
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
    refusedPipeline("dm195 a factor format other than half", ^(MTLRenderPipelineDescriptor* desc) {
        desc.tessellationFactorFormat = MTLTessellationFactorFormat(1); // supportsFP32TessFactors is NO
    });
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
        const uint32_t half = std::bit_cast<uint32_t>(0.5f);
        const uint64_t blitted = privateFactors.gpuAddress + 8, patchList = patchIndices.gpuAddress,
                       controlList = controlIndices.gpuAddress;
        require(hullReads(seen[0], {blitted, 0, 0}, {0, 32, half, 0, 0, 0}) &&
                hullReads(seen[1], {blitted, patchList + 4, 0}, {0, 32, half, 0, 1, 0}) &&
                hullReads(seen[3], {factors.gpuAddress, patchList, controlList}, {0, 0, half, 0, 1, 2}) &&
                hullReads(seen[4], {factors.gpuAddress, 0, controlList}, {0, 0, half, 0, 0, 0}),
                "dm195 the factors, indices, stride and scale of each draw");
        for (const size_t i : {0u, 1u, 3u, 4u})
            require(seen[i].regs.at(REG_A8XX_PC_DS_PARAM) == (A8XX_PC_DS_PARAM_SPACING(TESS_FRACTIONAL_EVEN) |
                    A8XX_PC_DS_PARAM_OUTPUT(TESS_CCW_TRIS)), "dm195 fractional even spacing, counterclockwise triangles");
    }

    // The descriptor's winding and factor step function reach the pipeline: the winding by its register, the
    // step function by the hull stage's code, whose length is not the same for all four.
    {
        const size_t start = dm05Fixture::readTrace().size();
        @autoreleasepool {
            auto commands = [queue commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:makePass()];
            [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:0];
            for (const auto step : {MTLTessellationFactorStepFunctionConstant, MTLTessellationFactorStepFunctionPerPatch,
                                    MTLTessellationFactorStepFunctionPerInstance,
                                    MTLTessellationFactorStepFunctionPerPatchAndPerInstance}) {
                auto* desc = descriptor(@"patch_triangle_vs", @"flat_fs");
                desc.tessellationOutputWindingOrder = MTLWindingClockwise;
                desc.tessellationFactorStepFunction = step;
                bind(encoder, create(desc));
                [encoder drawPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0
                       instanceCount:1 baseInstance:0];
            }
            [encoder endEncoding];
            finish(commands);
        }
        const auto seen = draws(start);
        require(seen.size() == 4, "dm195 a draw per step function");
        std::set<uint32_t> lengths;
        for (const auto& draw : seen) {
            require((draw.regs.at(REG_A8XX_PC_DS_PARAM) & A8XX_PC_DS_PARAM_OUTPUT__MASK) ==
                    A8XX_PC_DS_PARAM_OUTPUT(TESS_CW_TRIS), "dm195 clockwise triangles");
            lengths.insert(draw.regs.at(REG_A6XX_SP_HS_INSTR_SIZE));
        }
        require(lengths.size() > 1, "dm195 the hull stage of the factor step function");
    }

    // Two passes over one target are one GPU pass, unless a patch draw of the later one reads the target's
    // storage (here through another import of the same host pages, as dm-126).
    const size_t page = vm_page_size;
    void* pages = mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    require(pages != MAP_FAILED, "dm195 mmap");
    @autoreleasepool {
        auto whole = [device newBufferWithBytesNoCopy:pages length:2 * page options:shared deallocator:nil];
        auto alias = [device newBufferWithBytesNoCopy:pages length:page options:shared deallocator:nil];
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64
                                                                       height:32 mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageRenderTarget;
        auto hostTarget = [whole newTextureWithDescriptor:desc offset:0 bytesPerRow:256];
        require(alias && hostTarget && whole.gpuAddress != alias.gpuAddress, "dm195 two imports of the same pages");
        for (const int input : {0, 1, 2, 3, 4}) { // none, factors, patch indices, control point indices, arguments
            const auto before = readStats();
            @autoreleasepool {
                auto commands = [queue commandBuffer];
                for (const bool later : {false, true}) {
                    auto* pass = makePass();
                    pass.colorAttachments[0].texture = hostTarget;
                    pass.colorAttachments[0].loadAction = later ? MTLLoadActionLoad : MTLLoadActionClear;
                    const auto reads = [&](int which, id<MTLBuffer> buffer) { return later && input == which ? alias : buffer; };
                    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
                    bind(encoder, trianglePipeline);
                    [encoder setTessellationFactorBuffer:reads(1, factors) offset:0 instanceStride:0];
                    [encoder drawIndexedPatches:3 patchIndexBuffer:reads(2, patchIndices) patchIndexBufferOffset:0
                         controlPointIndexBuffer:reads(3, controlIndices) controlPointIndexBufferOffset:0
                                  indirectBuffer:reads(4, arguments) indirectBufferOffset:0];
                    [encoder endEncoding];
                }
                finish(commands);
            }
            require(readStats().renders - before.renders == (input ? 2u : 1u),
                    "dm195 a patch input on the attachment's host pages keeps the pass boundary");
        }
    }
    munmap(pages, 2 * page);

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

    // Two amplifications are two patch draws, each of every patch and instance, with its own id and slice.
    // Which view paints last where two share a pixel is not checked: Metal does not say, and an Apple GPU
    // alternates between them within a draw (metalmatrix tess.inc, tessViewsApart).
    {
        auto* desc = descriptor(@"patch_amplified_vs", @"amp_id_fs");
        desc.maxVertexAmplificationCount = 2;
        auto amplified = create(desc);
        auto* layers = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        layers.textureType = MTLTextureType2DArray;
        layers.arrayLength = 2;
        layers.storageMode = MTLStorageModePrivate;
        layers.usage = MTLTextureUsageRenderTarget;
        auto* pass = makePass();
        pass.colorAttachments[0].texture = [device newTextureWithDescriptor:layers];
        pass.renderTargetArrayLength = 2;
        const size_t start = dm05Fixture::readTrace().size();
        const std::array<MTLVertexAmplificationViewMapping, 2> mappings{{{0, 1}, {0, 0}}};
        @autoreleasepool {
            auto commands = [queue commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            bind(encoder, amplified);
            [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:16];
            [encoder setVertexAmplificationCount:2 viewMappings:mappings.data()];
            [encoder drawPatches:4 patchStart:0 patchCount:2 patchIndexBuffer:nil patchIndexBufferOffset:0
                   instanceCount:3 baseInstance:0];
            [encoder endEncoding];
            finish(commands);
        }
        const auto seen = draws(start);
        require(seen.size() == 2, "dm195 one patch draw per amplification");
        for (uint32_t view = 0; view < 2; ++view) {
            const auto& packet = seen[view];
            require(patches(packet) && packet.count == 2 && packet.instances == 3, "dm195 each view draws every patch and instance");
            require(packet.domain.size() > GFX_AMP_LAYER && packet.domain[GFX_AMP_INDEX] == view, "dm195 each view has its id");
            require((packet.domain[GFX_AMP_LAYER] & 0xffff) == mappings[view].renderTargetArrayIndexOffset,
                    "dm195 each view has its slice");
        }
    }

    // Each view is drawn in the viewport and the scissor rectangle its mapping names; an index past the count is
    // number 0, so one rectangle holds for every view. A later setViewport: is the one of every view again. An
    // ordinary draw after the views is in number 0, not in the last view's.
    {
        auto* desc = descriptor(@"patch_amplified_vs", @"amp_id_fs");
        desc.maxVertexAmplificationCount = 3;
        auto amplified = create(desc);
        const size_t start = dm05Fixture::readTrace().size();
        const std::array<MTLViewport, 3> ports{{{0, 0, 32, 64, 0, 1}, {16, 0, 48, 64, 0, 1}, {8, 0, 56, 64, 0, 1}}};
        const std::array<MTLScissorRect, 3> rects{{{0, 0, 8, 64}, {20, 0, 8, 64}, {40, 0, 8, 64}}};
        const std::array<MTLVertexAmplificationViewMapping, 3> mappings{{{2, 0}, {7, 0}, {1, 0}}};
        @autoreleasepool {
            auto commands = [queue commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:makePass()];
            bind(encoder, amplified);
            [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:0];
            [encoder setVertexAmplificationCount:3 viewMappings:mappings.data()];
            const auto draw = [&] {
                [encoder drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0
                       instanceCount:1 baseInstance:0];
            };
            [encoder setViewports:ports.data() count:3];
            [encoder setScissorRects:rects.data() count:3];
            draw();
            [encoder setVertexAmplificationCount:1 viewMappings:nil];
            draw();
            [encoder setVertexAmplificationCount:3 viewMappings:mappings.data()];
            [encoder setScissorRect:rects[1]];
            draw();
            [encoder setViewport:ports[1]];
            draw();
            [encoder endEncoding];
            finish(commands);
        }
        const auto seen = draws(start);
        const std::array<uint32_t, 10> views{2, 0, 1, 0, 2, 0, 1, 1, 1, 1}, scissors{2, 0, 1, 0, 1, 1, 1, 1, 1, 1};
        require(seen.size() == views.size(), "dm195 three draws of three views and an ordinary one");
        for (size_t i = 0; i < seen.size(); ++i) {
            const auto& port = ports[views[i]];
            const auto reg = [&](uint32_t name) { return seen[i].regs.at(name); };
            require(std::bit_cast<float>(reg(REG_A8XX_GRAS_CL_VIEWPORT(0))) == float(port.originX + port.width / 2) &&
                    std::bit_cast<float>(reg(REG_A8XX_GRAS_CL_VIEWPORT(0) + 1)) == float(port.width / 2), "dm195 a view's viewport");
            require((reg(REG_A8XX_GRAS_SC_SCREEN_SCISSOR(0)) & 0xffff) == rects[scissors[i]].x, "dm195 a view's scissor rectangle");
        }
    }

    // Two passes over one target that become one GPU pass: each draw keeps the views, the slices, the viewports and the
    // patch state of its own encoder, and an ordinary draw at either side of the seam has none of them.
    {
        auto* desc = descriptor(@"patch_amplified_vs", @"amp_id_fs");
        desc.maxVertexAmplificationCount = 2;
        auto amplified = create(desc);
        auto* layers = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        layers.textureType = MTLTextureType2DArray;
        layers.arrayLength = 2;
        layers.storageMode = MTLStorageModePrivate;
        layers.usage = MTLTextureUsageRenderTarget;
        auto layered = [device newTextureWithDescriptor:layers];
        const std::array<MTLViewport, 2> ports{{{0, 0, 32, 64, 0, 1}, {16, 0, 48, 64, 0, 1}}};
        const std::array<std::array<MTLVertexAmplificationViewMapping, 2>, 2> mappings{{{{{0, 0}, {1, 1}}}, {{{1, 0}, {0, 1}}}}};
        const size_t start = dm05Fixture::readTrace().size();
        const auto before = readStats();
        @autoreleasepool {
            auto commands = [queue commandBuffer];
            for (const bool later : {false, true}) {
                auto* pass = makePass();
                pass.colorAttachments[0].texture = layered;
                pass.colorAttachments[0].loadAction = later ? MTLLoadActionLoad : MTLLoadActionClear;
                pass.renderTargetArrayLength = 2;
                auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
                [encoder setViewports:ports.data() count:2];
                const auto ordinary = [&] {
                    bind(encoder, plainPipeline);
                    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                };
                if (later)
                    ordinary();
                bind(encoder, amplified);
                [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:0];
                [encoder setVertexAmplificationCount:2 viewMappings:mappings[later].data()];
                [encoder drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0
                       instanceCount:1 baseInstance:0];
                [encoder endEncoding];
            }
            finish(commands);
        }
        require(readStats().renders - before.renders == 1, "dm195 two passes of amplified patches over one target are one GPU pass");
        const auto seen = draws(start);
        require(seen.size() == 5, "dm195 the draws of both passes");
        const std::array<int, 5> view{0, 1, -1, 0, 1}, port{0, 1, 0, 1, 0};
        for (size_t i = 0; i < seen.size(); ++i) {
            require(std::bit_cast<float>(seen[i].regs.at(REG_A8XX_GRAS_CL_VIEWPORT(0))) == float(ports[port[i]].originX + ports[port[i]].width / 2),
                    "dm195 a joined draw's viewport");
            require(patches(seen[i]) == (view[i] >= 0) && bool(seen[i].subdraw) == (view[i] >= 0), "dm195 a joined draw's patch state");
            require(view[i] < 0 || (seen[i].domain.size() > GFX_AMP_LAYER && seen[i].domain[GFX_AMP_INDEX] == uint32_t(view[i]) &&
                                    (seen[i].domain[GFX_AMP_LAYER] & 0xffff) == uint32_t(view[i])), "dm195 a joined draw's id and slice");
        }
    }

    // A count of one takes its mapping too, in every kind of draw, if the pipeline's maximum is above one (M5 Pro,
    // measured); a pipeline whose maximum is one ignores it. The slice needs a shader that reads the draw's word. A
    // count of one without offsets is an ordinary draw.
    {
        auto* layers = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        layers.textureType = MTLTextureType2DArray;
        layers.arrayLength = 2;
        layers.storageMode = MTLStorageModePrivate;
        layers.usage = MTLTextureUsageRenderTarget;
        auto* pass = makePass();
        pass.colorAttachments[0].texture = [device newTextureWithDescriptor:layers];
        pass.renderTargetArrayLength = 2;
        const auto pipelineOf = [&](NSString* name, NSUInteger maximum) {
            auto* desc = descriptor(name, @"amp_id_fs");
            desc.maxVertexAmplificationCount = maximum;
            return create(desc);
        };
        auto plainTwo = pipelineOf(@"amp_vs", 2), patchTwo = pipelineOf(@"patch_amplified_vs", 2), plainOne = pipelineOf(@"amp_vs", 1);
        const std::array<MTLViewport, 2> ports{{{0, 0, 32, 64, 0, 1}, {16, 0, 48, 64, 0, 1}}};
        const std::array<MTLScissorRect, 2> rects{{{0, 0, 8, 64}, {20, 0, 8, 64}}};
        const MTLVertexAmplificationViewMapping second{1, 1}, onlyPort{1, 0}, onlySlice{0, 1}, zero{0, 0};
        const size_t start = dm05Fixture::readTrace().size();
        @autoreleasepool {
            auto commands = [queue commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            [encoder setViewports:ports.data() count:2];
            [encoder setScissorRects:rects.data() count:2];
            [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:0];
            const auto plain = [&] { [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; };
            const auto indexed = [&] {
                [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                                   indexBuffer:controlIndices indexBufferOffset:0];
            };
            bind(encoder, plainTwo);
            indexed(); // opens a batch
            [encoder setVertexAmplificationCount:1 viewMappings:&second];
            plain();
            indexed();
            bind(encoder, patchTwo);
            [encoder drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0
                   instanceCount:1 baseInstance:0];
            bind(encoder, plainOne);
            plain();
            indexed();
            bind(encoder, plainTwo);
            [encoder setVertexAmplificationCount:1 viewMappings:&zero];
            plain();
            indexed();
            [encoder setVertexAmplificationCount:1 viewMappings:&second];
            [encoder setVertexAmplificationCount:1 viewMappings:nil];
            plain();
            [encoder setVertexAmplificationCount:1 viewMappings:&onlyPort];
            plain();
            [encoder setVertexAmplificationCount:1 viewMappings:&onlySlice];
            indexed();
            [encoder endEncoding];
            finish(commands);
        }
        const auto seen = draws(start);
        const std::array<bool, 11> mapped{false, true, true, true, false, false, false, false, false, true, true};
        const std::array<uint32_t, 11> views{0, 1, 1, 1, 0, 0, 0, 0, 0, 1, 0}, slices{0, 1, 1, 1, 0, 0, 0, 0, 0, 0, 1};
        require(seen.size() == mapped.size(), "dm195 one draw for each of count one");
        for (size_t i = 0; i < seen.size(); ++i) {
            const auto reg = [&](uint32_t name) { return seen[i].regs.at(name); };
            const auto& port = ports[views[i]];
            require(std::bit_cast<float>(reg(REG_A8XX_GRAS_CL_VIEWPORT(0))) == float(port.originX + port.width / 2),
                    "dm195 the viewport of a count of one");
            require((reg(REG_A8XX_GRAS_SC_SCREEN_SCISSOR(0)) & 0xffff) == rects[views[i]].x, "dm195 the scissor of a count of one");
            const bool patch = patches(seen[i]);
            const bool writesSlice = reg(patch ? REG_A8XX_PC_DS_CNTL : REG_A8XX_PC_VS_CNTL) & A8XX_PC_VS_CNTL_LAYER;
            require(writesSlice == mapped[i], "dm195 only a mapped draw's function writes a slice");
            const auto& block = patch ? seen[i].domain : seen[i].vertex;
            require(!mapped[i] || (block.size() > GFX_AMP_LAYER && block[GFX_AMP_INDEX] == 0 &&
                                   (block[GFX_AMP_LAYER] & 0xffff) == slices[i]),
                    "dm195 the slice of a count of one");
        }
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
