/* SPDX-License-Identifier: MIT */
// dm-114: indirect draws (Blender's viewport on pad1, Step 78: drawIndexedPrimitives:indexType:
// indexBuffer:indexBufferOffset:indirectBuffer:indirectBufferOffset: was a missing selector and
// failed its command buffer). Verifies that an indirect draw:
//   1) uses the command processor's full Metal record, index-buffer bounds and restart state;
//   2) consumes shared records and a private record written by an earlier blit encoder;
//   3) fails a misaligned or out-of-range buffer binding before submitting any draw.

namespace dm114Fixture {

constexpr uint32_t kRegPcCntl = 0x9b01;
constexpr uint32_t kRegPcRestartIndex = 0x9b15;

struct IndirectPacket {
    bool indexed = false;
    uint32_t initiator = 0;
    uint64_t index_address = 0;
    uint32_t max_indices = 0;
    uint64_t arguments_address = 0;
    uint32_t pc_cntl = 0;
    uint32_t restart_index = 0;
};

void auditDrawIb(std::span<const uint32_t> words, std::vector<IndirectPacket>& packets)
{
    uint32_t pc_cntl = 0, restart_index = 0;
    for (size_t i = 0; i < words.size();) {
        const uint32_t header = words[i];
        if (pkt_is_type4(header)) {
            const uint32_t reg = type4_pkt_offset(header), count = type4_pkt_size(header);
            require(i + 1 + count <= words.size(), "dm114 truncated type4 packet");
            for (uint32_t j = 0; j < count; ++j) {
                if (reg + j == kRegPcCntl)
                    pc_cntl = words[i + 1 + j];
                else if (reg + j == kRegPcRestartIndex)
                    restart_index = words[i + 1 + j];
            }
            i += 1 + count;
        } else if (pkt_is_type7(header)) {
            const uint32_t opcode = cp_type7_opcode(header), count = type7_pkt_size(header);
            require(i + 1 + count <= words.size(), "dm114 truncated type7 packet");
            if (opcode == CP_DRAW_INDIRECT_MULTI) {
                const bool indexed = count == 9;
                require(indexed || count == 6, "dm114 unexpected indirect draw length");
                require(words[i + 2] == (indexed ? INDIRECT_OP_INDEXED : INDIRECT_OP_NORMAL) &&
                        words[i + 3] == 1 && words[i + count] == (indexed ? 20u : 16u),
                        "dm114 expected one complete Metal record");
                require(i > 0 && words[i - 1] == pm4_pkt7_hdr(CP_WAIT_FOR_ME, 0),
                        "dm114 indirect record read must wait for ME");
                const auto address = [&](size_t at) { return uint64_t(words[at]) | uint64_t(words[at + 1]) << 32; };
                packets.push_back({indexed, words[i + 1], indexed ? address(i + 4) : 0,
                                   indexed ? words[i + 6] : 0, address(i + (indexed ? 7 : 4)),
                                   pc_cntl, restart_index});
            } else {
                require(opcode != CP_DRAW_INDX_OFFSET && opcode != CP_DRAW_INDX_INDIRECT && opcode != CP_DRAW_INDIRECT,
                        "dm114 unexpected draw packet in an indirect pass");
            }
            i += 1 + count;
        } else {
            require(false, "dm114 invalid PM4 packet header in draw IB");
        }
    }
}

std::vector<IndirectPacket> indirectPacketsSince(size_t start)
{
    std::vector<IndirectPacket> packets;
    const auto records = dm05Fixture::readTrace();
    for (size_t i = start; i < records.size(); ++i) {
        const auto& record = records[i];
        if (record.meta.kind != uint32_t(DMTraceKind::ib))
            continue;
        require((record.data.size() & 3) == 0, "dm114 non-dword IB body");
        const bool primary = record.payload.parent == 0 ||
            (record.payload.parent <= records.size() &&
             records[record.payload.parent - 1].meta.kind == uint32_t(DMTraceKind::attempt));
        if (primary)
            continue;
        std::vector<uint32_t> words(record.data.size() / 4);
        if (!record.data.empty())
            std::memcpy(words.data(), record.data.data(), record.data.size());
        auditDrawIb(words, packets);
    }
    return packets;
}

// Metal's MTLDrawIndexedPrimitivesIndirectArguments and MTLDrawPrimitivesIndirectArguments.
struct Arguments {
    uint32_t count, instances, start;
    int32_t vertex;
    uint32_t baseInstance;
};
static_assert(sizeof(Arguments) == 20);

} // namespace dm114Fixture

static void dm114(id<MTLDevice> device, char** argv)
{
    using namespace dm114Fixture;

    const auto support = sel_registerName("supportsIndirectDrawAndDispatch");
    require([device respondsToSelector:support] && ((BOOL (*)(id, SEL))objc_msgSend)(device, support),
            "dm114 the device advertises native indirect draws and dispatch");
    auto shaders = library(device, argv[2]);
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto queue = [device newCommandQueue];
    require(pipeline && queue, "dm114 pipeline/queue creation");

    auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                         width:64 height:64 mipmapped:NO];
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:descriptor];
    require(target != nil, "dm114 target texture");

    // Three vertices, as a direct indexed draw of dm-40 binds them.
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    const std::array<uint16_t, 6> indices16{0, 1, 2, 2, 1, 0};
    auto indexBuffer = [device newBufferWithBytes:indices16.data() length:sizeof(indices16) options:shared];
    require(vertex && indexBuffer, "dm114 stream setup");

    const auto makePass = [target] {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        return pass;
    };

    // Include an index-buffer byte offset independently of the record's index start and byte offset.
    {
        const Arguments records[3] = {{3, 1, 0, 0, 0}, {3, 2, 2, 0, 7}, {3, 1, 0, 0, 0}};
        auto arguments = [device newBufferWithBytes:records length:sizeof(records) options:shared];
        auto privateArguments = [device newBufferWithLength:sizeof(Arguments) options:MTLResourceStorageModePrivate];
        require(arguments && privateArguments, "dm114 argument buffers");
        const auto before = readStats();
        const size_t t0 = dm05Fixture::readTrace().size();
        @autoreleasepool {
            auto cb = [queue commandBuffer];
            auto blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:arguments sourceOffset:sizeof(Arguments) toBuffer:privateArguments
               destinationOffset:0 size:sizeof(Arguments)];
            [blit endEncoding];
            auto enc = [cb renderCommandEncoderWithDescriptor:makePass()];
            [enc setRenderPipelineState:pipeline];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexType:MTLIndexTypeUInt16 indexBuffer:indexBuffer
                       indexBufferOffset:0 indirectBuffer:arguments indirectBufferOffset:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:indexBuffer
                       indexBufferOffset:2 indirectBuffer:arguments indirectBufferOffset:sizeof(Arguments)];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:arguments indirectBufferOffset:2 * sizeof(Arguments)];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:indexBuffer
                       indexBufferOffset:2 indirectBuffer:privateArguments indirectBufferOffset:0];
            [enc endEncoding];
            finish(cb);
        }
        const auto packets = indirectPacketsSince(t0);
        require(packets.size() == 4, "dm114 expected the command processor's four indirect draws");
        const uint64_t indexAddress = indexBuffer.gpuAddress;
        for (size_t i = 0; i < packets.size(); ++i) {
            const auto& packet = packets[i];
            // vgt_draw_initiator_a4xx: SOURCE_SELECT bits [7:6]: 0 is the index buffer, 2 is no indices.
            require(((packet.initiator >> 6) & 3u) == (packet.indexed ? 0u : 2u),
                    "dm114 indirect draw selects the wrong vertex source");
            require(((packet.initiator >> 10) & 3u) == (packet.indexed ? 1u : 0u),
                    "dm114 indirect draw carries the wrong index size");
            if (packet.indexed) {
                const unsigned offsetIndices = i == 0 ? 0 : 1;
                require(packet.index_address == indexAddress + 2 * offsetIndices &&
                        packet.max_indices == indices16.size() - offsetIndices,
                        "dm114 indexed indirect draw names another index buffer or size");
                // Metal's rule, as for a direct draw: the strip (draw 0) restarts on 0xFFFF, a list does not.
                require(packet.pc_cntl == (i == 0 ? 1u : 0u) && packet.restart_index == 0xffffu,
                        "dm114 indexed indirect draw must restart a strip on 0xFFFF and not a list, as a direct one does");
            } else {
                require(packet.pc_cntl == 0u, "dm114 indirect draw without indices must not restart");
            }
            const uint64_t expected = (i == 3 ? privateArguments.gpuAddress
                                              : arguments.gpuAddress + (i == 1 ? sizeof(Arguments) : i == 2 ? 2 * sizeof(Arguments) : 0));
            require(packet.arguments_address == expected,
                    "dm114 indirect draw reads its arguments from another address");
        }
        const auto after = readStats();
        require(after.waits == before.waits + 1 && after.renderJobs == before.renderJobs + 1 &&
                (after.order & 0xffu) == 0x23u,
                "dm114 the blit producing the arguments precedes the indirect draw in the same job");
        // The trace captures DMA inputs at submit time, before the blit
        // executes. Read back the private record after its producer retires.
        auto readback = [device newBufferWithLength:sizeof(Arguments) options:shared];
        require(readback, "dm114 allocate indirect argument readback");
        auto readbackCmd = [queue commandBuffer];
        auto readbackBlit = [readbackCmd blitCommandEncoder];
        [readbackBlit copyFromBuffer:privateArguments sourceOffset:0 toBuffer:readback
                 destinationOffset:0 size:sizeof(Arguments)];
        [readbackBlit endEncoding];
        finish(readbackCmd);
        require(std::memcmp(readback.contents, &records[1], sizeof(Arguments)) == 0,
                "dm114 retired blit produced the complete private argument record");
    }

    // Each malformed binding fails its command buffer before emitting a draw.
    const auto refused = [&](const char* what, NSUInteger argsOffset, NSUInteger indexAt) {
        const Arguments record{3, 1, 0, 0, 0};
        auto arguments = [device newBufferWithBytes:&record length:sizeof(record) options:shared];
        const size_t t0 = dm05Fixture::readTrace().size();
        @autoreleasepool {
            auto cb = [queue commandBuffer];
            auto enc = [cb renderCommandEncoderWithDescriptor:makePass()];
            [enc setRenderPipelineState:pipeline];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:indexBuffer
                       indexBufferOffset:indexAt indirectBuffer:arguments indirectBufferOffset:argsOffset];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            require(cb.status == MTLCommandBufferStatusError && cb.error, what);
        }
        require(indirectPacketsSince(t0).empty(), "dm114 a refused indirect draw reached the hardware");
    };
    refused("dm114 an unaligned argument offset must fail the command buffer", 2, 0);
    refused("dm114 a record past its buffer's end must fail the command buffer", sizeof(Arguments) - 4, 0);
    refused("dm114 an unaligned index offset must fail the command buffer", 0, 1);
    refused("dm114 an index binding past its buffer's end must fail the command buffer", 0, sizeof(indices16));

    // The encoder is whole again: the first record draws once more.
    {
        const Arguments record = {3, 1, 0, 0, 0};
        auto arguments = [device newBufferWithBytes:&record length:sizeof(record) options:shared];
        const size_t t0 = dm05Fixture::readTrace().size();
        @autoreleasepool {
            auto cb = [queue commandBuffer];
            auto enc = [cb renderCommandEncoderWithDescriptor:makePass()];
            [enc setRenderPipelineState:pipeline];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:indexBuffer
                       indexBufferOffset:0 indirectBuffer:arguments indirectBufferOffset:0];
            [enc endEncoding];
            finish(cb);
        }
        require(indirectPacketsSince(t0).size() == 1, "dm114 the encoder did not recover");
    }

    printf("dm-114: native full-record indirect draws read shared and blit-produced private arguments\n");
}
