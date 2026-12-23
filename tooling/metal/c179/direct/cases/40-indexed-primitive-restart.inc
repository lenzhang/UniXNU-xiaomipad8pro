/* SPDX-License-Identifier: MIT */
// dm-40: RCA-clock-field regression — Metal indexed strips always enable
// primitive restart (0xFFFF for UInt16, 0xFFFFFFFF for UInt32); a list does not
// restart (0xFFFF is vertex 65535 on the Mac, W-136 V29) unless the GL renderer's
// SPI setPrimitiveRestartEnabled: turned restart on for every topology.
// Verifies that drawIndexedPrimitives:
//   0) leaves PC_CNTL.PRIMITIVE_RESTART = 0 for a list, and sets it for a list
//      after setPrimitiveRestartEnabled:YES,
//   1) emits PC_CNTL.PRIMITIVE_RESTART = 1, VPC_PC_CNTL.PRIMITIVE_RESTART = 1,
//      and PC_RESTART_INDEX = 0xFFFF / 0xFFFFFFFF before CP_DRAW_INDX_OFFSET,
//   2) draws with stage_in vertex buffers sized to the actual vertices (the
//      restart index names no vertex; VFD_VERTEX_BUFFER_SIZE bounds the fetches,
//      W-136 V24),
//   3) turns PC_CNTL.PRIMITIVE_RESTART back off for non-indexed draws in the
//      same pass and restores it for subsequent indexed draws.

namespace dm40Fixture {

constexpr uint32_t kRegPcCntl = 0x9b01;
constexpr uint32_t kRegPcRestartIndex = 0x9b15;
constexpr uint32_t kRegVpcPcCntl = 0x930f;

struct DrawSnapshot {
    bool indexed = false;
    bool has_pc = false;
    bool has_vpc = false;
    bool has_restart = false;
    uint32_t pc_cntl = 0;
    uint32_t vpc_pc_cntl = 0;
    uint32_t restart_index = 0;
};

void auditDrawIb(std::span<const uint32_t> words, std::vector<DrawSnapshot>& draws)
{
    bool has_pc = false, has_vpc = false, has_restart = false;
    uint32_t pc_cntl = 0, vpc_pc_cntl = 0, restart_index = 0;
    for (size_t i = 0; i < words.size();) {
        const uint32_t hdr = words[i];
        if (pkt_is_type4(hdr)) {
            const uint32_t reg = type4_pkt_offset(hdr);
            const uint32_t cnt = type4_pkt_size(hdr);
            require(i + 1 + cnt <= words.size(), "dm40 truncated type4 packet");
            for (uint32_t j = 0; j < cnt; ++j) {
                const uint32_t addr = reg + j;
                const uint32_t val = words[i + 1 + j];
                if (addr == kRegPcCntl) {
                    pc_cntl = val;
                    has_pc = true;
                } else if (addr == kRegVpcPcCntl) {
                    vpc_pc_cntl = val;
                    has_vpc = true;
                } else if (addr == kRegPcRestartIndex) {
                    restart_index = val;
                    has_restart = true;
                }
            }
            i += 1 + cnt;
        } else if (pkt_is_type7(hdr)) {
            const uint32_t opc = cp_type7_opcode(hdr);
            const uint32_t cnt = type7_pkt_size(hdr);
            require(i + 1 + cnt <= words.size(), "dm40 truncated type7 packet");
            if (opc == CP_DRAW_INDX_OFFSET && cnt >= 1) {
                const uint32_t initiator = words[i + 1];
                // vgt_draw_initiator_a4xx: SOURCE_SELECT bits [7:6] == 0 (DMA indexed), 2 (AUTO_INDEX)
                const bool indexed = ((initiator >> 6) & 3u) == 0u;
                draws.push_back({indexed, has_pc, has_vpc, has_restart, pc_cntl, vpc_pc_cntl, restart_index});
            }
            i += 1 + cnt;
        } else {
            require(false, "dm40 invalid PM4 packet header in draw IB");
        }
    }
}

std::vector<DrawSnapshot> collectDrawsSince(size_t start_index)
{
    std::vector<DrawSnapshot> out;
    const auto records = dm05Fixture::readTrace();
    for (size_t idx = start_index; idx < records.size(); ++idx) {
        const auto& rec = records[idx];
        if (rec.meta.kind != uint32_t(DMTraceKind::ib))
            continue;
        require((rec.data.size() & 3) == 0, "dm40 non-dword IB body");
        const bool isPrimary = rec.payload.parent == 0 ||
            (rec.payload.parent <= records.size() &&
             records[rec.payload.parent - 1].meta.kind == uint32_t(DMTraceKind::attempt));
        if (isPrimary)
            continue;
        std::vector<uint32_t> words(rec.data.size() / 4);
        if (!rec.data.empty())
            std::memcpy(words.data(), rec.data.data(), rec.data.size());
        auditDrawIb(words, out);
    }
    return out;
}

} // namespace dm40Fixture

static void dm40(id<MTLDevice> device, char** argv)
{
    using namespace dm40Fixture;

    auto shaders = library(device, argv[2]);
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto queue = [device newCommandQueue];
    require(pipeline && queue, "dm40 pipeline/queue creation");

    auto* texDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                       width:64 height:64 mipmapped:NO];
    texDesc.storageMode = MTLStorageModePrivate;
    texDesc.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:texDesc];
    require(target != nil, "dm40 target texture");

    // Only 3 vertices in the stage_in vertex buffer: the 0xFFFF / 0xFFFFFFFF restart
    // sentinels name no vertex, and the draws are not refused.
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    const std::array<uint16_t, 7> strip16{0, 1, 2, 0xffffu, 0, 1, 2};
    const std::array<uint32_t, 7> strip32{0, 1, 2, 0xffffffffu, 0, 1, 2};
    const std::array<uint16_t, 3> allRestart16{0xffffu, 0xffffu, 0xffffu};
    auto ib16 = [device newBufferWithBytes:strip16.data() length:sizeof(strip16) options:shared];
    auto ib32 = [device newBufferWithBytes:strip32.data() length:sizeof(strip32) options:shared];
    auto ibAllRestart = [device newBufferWithBytes:allRestart16.data() length:sizeof(allRestart16) options:shared];
    require(vertex && ib16 && ib32 && ibAllRestart, "dm40 buffer setup");

    auto makePass = [&] {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        return pass;
    };

    // 0. A UInt16 triangle list does not restart (Metal's rule); after the GL renderer's
    //    SPI setPrimitiveRestartEnabled:YES the same list restarts (GL's rule).
    {
        auto plainIb = [device newBufferWithBytes:indices.data() length:sizeof(indices) options:shared];
        require(plainIb != nil, "dm40 plain index buffer");
        for (const bool spi : {false, true}) {
            const size_t t0 = dm05Fixture::readTrace().size();
            @autoreleasepool {
                auto cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:makePass()];
                if (spi) {
                    const SEL restart = sel_registerName("setPrimitiveRestartEnabled:");
                    require([(id)enc respondsToSelector:restart], "dm40 encoder lacks setPrimitiveRestartEnabled:");
                    ((void (*)(id, SEL, BOOL))objc_msgSend)(enc, restart, YES);
                }
                [enc setRenderPipelineState:pipeline];
                [enc setVertexBuffer:vertex offset:0 atIndex:0];
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:indices.size()
                                 indexType:MTLIndexTypeUInt16 indexBuffer:plainIb indexBufferOffset:0];
                [enc endEncoding];
                finish(cb);
            }
            const auto draws = collectDrawsSince(t0);
            require(!draws.empty(), "dm40 UInt16 list emitted no draw IB");
            for (const auto& d : draws) {
                require(d.indexed && d.has_pc && d.has_vpc && d.has_restart,
                        "dm40 UInt16 list missing PC_CNTL/VPC_PC_CNTL/PC_RESTART_INDEX");
                require(d.pc_cntl == (spi ? 1u : 0u) && d.vpc_pc_cntl == (spi ? 1u : 0u),
                        spi ? "dm40 UInt16 list after setPrimitiveRestartEnabled:YES must restart"
                            : "dm40 UInt16 list must not restart (Metal restarts strips only)");
                require(d.restart_index == 0xffffu, "dm40 UInt16 list must set PC_RESTART_INDEX to 0xFFFF");
            }
        }
    }

    // 1. UInt16 TriangleStrip with 0xFFFF restart index (RenderBox path_distance_vertex shape).
    {
        const size_t t0 = dm05Fixture::readTrace().size();
        @autoreleasepool {
            auto cb = [queue commandBuffer];
            auto enc = [cb renderCommandEncoderWithDescriptor:makePass()];
            [enc setRenderPipelineState:pipeline];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:strip16.size()
                             indexType:MTLIndexTypeUInt16 indexBuffer:ib16 indexBufferOffset:0];
            [enc endEncoding];
            finish(cb);
        }
        const auto draws = collectDrawsSince(t0);
        require(!draws.empty(), "dm40 UInt16 strip emitted no draw IB");
        for (const auto& d : draws) {
            require(d.indexed && d.has_pc && d.has_vpc && d.has_restart,
                    "dm40 UInt16 strip missing PC_CNTL/VPC_PC_CNTL/PC_RESTART_INDEX");
            require(d.pc_cntl == 1u && d.vpc_pc_cntl == 1u,
                    "dm40 UInt16 strip must enable PC_CNTL.PRIMITIVE_RESTART and VPC_PC_CNTL.PRIMITIVE_RESTART");
            require(d.restart_index == 0xffffu,
                    "dm40 UInt16 strip must set PC_RESTART_INDEX to 0xFFFF");
        }
    }

    // 2. UInt32 TriangleStrip with 0xFFFFFFFF restart index.
    {
        const size_t t0 = dm05Fixture::readTrace().size();
        @autoreleasepool {
            auto cb = [queue commandBuffer];
            auto enc = [cb renderCommandEncoderWithDescriptor:makePass()];
            [enc setRenderPipelineState:pipeline];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:strip32.size()
                             indexType:MTLIndexTypeUInt32 indexBuffer:ib32 indexBufferOffset:0];
            [enc endEncoding];
            finish(cb);
        }
        const auto draws = collectDrawsSince(t0);
        require(!draws.empty(), "dm40 UInt32 strip emitted no draw IB");
        for (const auto& d : draws) {
            require(d.indexed && d.has_pc && d.has_vpc && d.has_restart,
                    "dm40 UInt32 strip missing PC_CNTL/VPC_PC_CNTL/PC_RESTART_INDEX");
            require(d.pc_cntl == 1u && d.vpc_pc_cntl == 1u,
                    "dm40 UInt32 strip must enable PC_CNTL.PRIMITIVE_RESTART and VPC_PC_CNTL.PRIMITIVE_RESTART");
            require(d.restart_index == 0xffffffffu,
                    "dm40 UInt32 strip must set PC_RESTART_INDEX to 0xFFFFFFFF");
        }
    }

    // 3. Mixed pass: indexed UInt16 -> non-indexed -> indexed UInt16 + all-restart edge case.
    {
        const size_t t0 = dm05Fixture::readTrace().size();
        @autoreleasepool {
            auto cb = [queue commandBuffer];
            auto enc = [cb renderCommandEncoderWithDescriptor:makePass()];
            [enc setRenderPipelineState:pipeline];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:strip16.size()
                             indexType:MTLIndexTypeUInt16 indexBuffer:ib16 indexBufferOffset:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:allRestart16.size()
                             indexType:MTLIndexTypeUInt16 indexBuffer:ibAllRestart indexBufferOffset:0];
            [enc endEncoding];
            finish(cb);
        }
        const auto draws = collectDrawsSince(t0);
        require(draws.size() >= 3 && (draws.size() % 3) == 0,
                "dm40 mixed pass expected multiples of 3 draws");
        for (size_t i = 0; i < draws.size(); i += 3) {
            require(draws[i].indexed && draws[i].pc_cntl == 1u && draws[i].vpc_pc_cntl == 1u &&
                    draws[i].restart_index == 0xffffu,
                    "dm40 mixed draw 0 (indexed) restart state wrong");
            require(!draws[i + 1].indexed && draws[i + 1].pc_cntl == 0u && draws[i + 1].vpc_pc_cntl == 0u,
                    "dm40 mixed draw 1 (non-indexed) must clear PRIMITIVE_RESTART");
            require(draws[i + 2].indexed && draws[i + 2].pc_cntl == 1u && draws[i + 2].vpc_pc_cntl == 1u &&
                    draws[i + 2].restart_index == 0xffffu,
                    "dm40 mixed draw 2 (all-restart indexed) must re-enable PRIMITIVE_RESTART");
        }
    }

    printf("dm-40: indexed primitive restart PM4 + bounds OK (list off / SPI on, UInt16 0xFFFF, UInt32 0xFFFFFFFF, mixed)\n");
}
