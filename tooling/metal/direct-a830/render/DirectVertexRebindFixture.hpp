/* SPDX-License-Identifier: MIT */
#pragma once

#import <Metal/Metal.h>
#include "fd6_hw.h"
#include "adreno_pm4.xml.h"
#include "freedreno_pm4.h"
#include <array>
#include <cstring>
#include <span>
#include <stdexcept>

namespace vertex_rebind {

using XY = std::array<float, 2>;
using Transform = std::array<float, 4>;
inline constexpr Transform frame{.55f, .45f, 0.f, -.20f};
inline constexpr Transform marker{.20f, -.20f, 0.f, .68f};
inline constexpr std::array<XY, 16> frame_vertices{{
    {-1, -1}, {-1, 1}, {-1, 1}, {1, 1}, {1, 1}, {1, -1}, {1, -1}, {-1, -1},
    {-1, -1}, {0, 0}, {-1, 1}, {0, 0}, {1, 1}, {0, 0}, {1, -1}, {0, 0},
}};
inline constexpr std::array<XY, 3> marker_vertices{{{-1, 1}, {1, 1}, {0, 0}}};
inline constexpr size_t marker_offset = 256;

struct Variant {
    const char* name;
    bool camera = false;
    bool offset = false;
    bool indexed = false;
};
inline constexpr Variant variants[] = {
    {"camera", true}, {"buffer-only"}, {"offset-only", false, true},
    {"indexed-storage", true, false, true},
};

// The probes run along the triangle's centerline, away from the frame lines.
inline constexpr XY probe_y{.1f, .55f};
inline bool covers(float y, const Transform& transform)
{
    const float tip = transform[3];
    const float base = tip + transform[1];
    return (tip < y && y < base) || (base < y && y < tip);
}

inline void check(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

struct Buffers {
    id<MTLBuffer> initial;
    id<MTLBuffer> final;
};

struct Range {
    uint64_t address;
    uint32_t bytes, padding;
};

// Follow the UBO load consumed by each draw, then decode its slot 0 range.
// The fixture's shaders each use a single VS UBO for the driver data.
template<class ReadUpload>
size_t check_draws(std::span<const uint32_t> words, Variant variant,
                   std::array<uint64_t, 2> expected, ReadUpload read_upload)
{
    uint64_t data = 0;
    size_t draws = 0;
    bool invalidated = false;
    const auto invalidate = SP_UPDATE_CNTL(A8XX, .vs_state = true);
    while (!words.empty()) {
        const uint32_t header = words.front();
        const bool pkt4 = pkt_is_type4(header);
        check(pkt4 || pkt_is_type7(header), "invalid vertex rebind PM4 packet");
        const size_t count = pkt4 ? type4_pkt_size(header) : type7_pkt_size(header);
        check(count < words.size(), "truncated vertex rebind PM4 packet");
        auto payload = words.subspan(1, count);
        words = words.subspan(1 + count);
        if (pkt4) {
            const auto reg = type4_pkt_offset(header);
            if (reg <= invalidate.reg && invalidate.reg - reg < count &&
                (payload[invalidate.reg - reg] & invalidate.value)) {
                invalidated = true;
                data = 0;
            }
            continue;
        }
        const auto op = cp_type7_opcode(header);
        if (op == CP_LOAD_STATE6_GEOM && count == 5 &&
            (payload[0] & CP_LOAD_STATE6_0_STATE_TYPE__MASK) == CP_LOAD_STATE6_0_STATE_TYPE(ST6_UBO) &&
            (payload[0] & CP_LOAD_STATE6_0_STATE_BLOCK__MASK) == CP_LOAD_STATE6_0_STATE_BLOCK(SB6_VS_SHADER) &&
            (payload[0] & CP_LOAD_STATE6_0_STATE_SRC__MASK) == CP_LOAD_STATE6_0_STATE_SRC(SS6_DIRECT))
            data = payload[3] | uint64_t(payload[4] & A6XX_UBO_1_BASE_HI__MASK) << 32;
        if (op != CP_DRAW_INDX_OFFSET)
            continue;
        const bool lines = draws == 0 && variant.camera;
        check(draws < expected.size() && count == 3 && payload[1] == 1 &&
              payload[2] == (lines ? frame_vertices.size() : marker_vertices.size()) &&
              (payload[0] & CP_DRAW_INDX_OFFSET_0_PRIM_TYPE__MASK) ==
                  CP_DRAW_INDX_OFFSET_0_PRIM_TYPE(lines ? DI_PT_LINELIST : DI_PT_TRILIST),
              "unexpected draw topology, vertex or instance count");
        check(invalidated && data != 0, "draw must invalidate and reload VS driver data");
        const auto uploaded = read_upload(data);
        Range range{};
        check(uploaded.size() >= sizeof(range), "missing slot 0 from VS driver data");
        std::memcpy(&range, uploaded.data(), sizeof(range));
        check(range.address == expected[draws] && range.bytes >= sizeof(Transform),
              "draw uses stale vertex slot 0");
        ++draws;
        data = 0;
        invalidated = false;
    }
    return draws;
}

inline Buffers encode(id<MTLDevice> device, id<MTLLibrary> library,
                      id<MTLCommandBuffer> command, id<MTLTexture> target, Variant variant)
{
    auto* desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [library newFunctionWithName:variant.indexed ? @"vertex_rebind_indexed_vs" :
                                                                      @"vertex_rebind_constant_vs"];
    desc.fragmentFunction = [library newFunctionWithName:@"vertex_rebind_fs"];
    desc.colorAttachments[0].pixelFormat = target.pixelFormat;
    desc.vertexDescriptor.attributes[0].format = MTLVertexFormatFloat2;
    desc.vertexDescriptor.attributes[0].bufferIndex = 1;
    desc.vertexDescriptor.layouts[1].stride = sizeof(XY);
    NSError* error = nil;
    auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    check(pipeline != nil, error.localizedDescription.UTF8String ?: "create vertex rebind pipeline");

    constexpr auto shared = MTLResourceStorageModeShared;
    Buffers transforms;
    if (variant.offset) {
        std::array<Transform, marker_offset / sizeof(Transform) + 1> records{};
        records.front() = frame;
        records.back() = marker;
        transforms.initial = [device newBufferWithBytes:records.data() length:sizeof(records) options:shared];
        transforms.final = transforms.initial;
    } else {
        transforms.initial = [device newBufferWithBytes:frame.data() length:sizeof(frame) options:shared];
        transforms.final = [device newBufferWithBytes:marker.data() length:sizeof(marker) options:shared];
    }
    auto triangle = [device newBufferWithBytes:marker_vertices.data() length:sizeof(marker_vertices) options:shared];
    auto lines = variant.camera ?
        [device newBufferWithBytes:frame_vertices.data() length:sizeof(frame_vertices) options:shared] : triangle;
    check(transforms.initial && transforms.final && lines && triangle, "allocate vertex rebind buffers");

    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto enc = [command renderCommandEncoderWithDescriptor:pass];
    check(enc != nil, "create vertex rebind encoder");
    [enc setRenderPipelineState:pipeline];
    [enc setVertexBuffer:transforms.initial offset:0 atIndex:0];
    [enc setVertexBuffer:lines offset:0 atIndex:1];
    [enc drawPrimitives:variant.camera ? MTLPrimitiveTypeLine : MTLPrimitiveTypeTriangle
             vertexStart:0 vertexCount:variant.camera ? frame_vertices.size() : marker_vertices.size()
           instanceCount:1 baseInstance:0];
    if (variant.offset)
        [enc setVertexBufferOffset:marker_offset atIndex:0];
    else
        [enc setVertexBuffer:transforms.final offset:0 atIndex:0];
    if (variant.camera)
        [enc setVertexBuffer:triangle offset:0 atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:marker_vertices.size()
           instanceCount:1 baseInstance:0];
    [enc endEncoding];
    return transforms;
}

} // namespace vertex_rebind
