/* SPDX-License-Identifier: MIT */
#pragma once

#include "render/DirectRenderEngine.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <type_traits>

// The storage of an indirect command buffer: a header, then one record per command, in the layout the AIR
// translator's kernels write (metal2vulkan indirect_commands.rs; direct-a830/air/air.rs asserts it). The CPU's
// setters write the same records, so a command can take its state from both. A zero record is a reset command.
inline constexpr size_t directICBBufferSlots = 31;

enum class DirectICBAction : uint32_t { none, groups, threads, draw, draw_indexed };

enum DirectICBPolicy : uint32_t {
    directICBCompute = 1, directICBRender = 2, directICBGroups = 4, directICBThreads = 8, directICBDraw = 16,
    directICBDynamicStride = 32, directICBInheritPipeline = 64, directICBInheritBuffers = 128, directICBDrawIndexed = 256,
};

struct DirectICBHeader {
    uint32_t capacity;
    uint32_t fault;    // set by a shader whose command the descriptor does not allow
    uint32_t policy;   // DirectICBPolicy
    uint32_t counts;   // bytes: kernel (or object), vertex, fragment buffers, threadgroup lengths
};

struct alignas(8) DirectICBRecord {
    DirectICBAction action;
    uint32_t barrier;
    uint64_t pipeline; // gpuResourceID
    // groups, threads: grid, threadgroup, stage-in origin and size (three words each). draw: primitive, start, count,
    // instances, base instance. draw_indexed: primitive, count, index type, instances, index address (two words),
    // base vertex, base instance.
    uint32_t arguments[12];
    struct Buffer {
        uint64_t address;
        uint64_t stride; // all ones: the pipeline's; an unset slot is all zero
    } buffers[4][32];    // kernel, vertex, fragment, object
    uint32_t threadgroup[31];
    uint16_t imageblock[2];
    uint32_t state;
    // A render command's, for the command processor: the setters and directICBEncodeDraw keep them beside the above.
    piano::a830::render::RecordOperands operands;
};
static_assert(std::is_standard_layout_v<DirectICBRecord> && std::is_trivially_copyable_v<DirectICBRecord>);
static_assert(sizeof(DirectICBHeader) == 16 && sizeof(DirectICBRecord) == piano::a830::render::record_bytes &&
              offsetof(DirectICBRecord, pipeline) == 8 && offsetof(DirectICBRecord, arguments) == 16 &&
              offsetof(DirectICBRecord, buffers) == 64 && offsetof(DirectICBRecord, threadgroup) == 2112 &&
              offsetof(DirectICBRecord, imageblock) == 2236 && offsetof(DirectICBRecord, state) == 2240 &&
              offsetof(DirectICBRecord, operands) == piano::a830::render::record_operands &&
              offsetof(DirectICBRecord, buffers[2][3]) == piano::a830::render::record_buffer(true, 3) &&
              offsetof(DirectICBRecord, operands.extents[1][3]) == piano::a830::render::record_extent(true, 3));

// The draw of a command as a command processor takes it (metal2vulkan's hardware_draw writes the same words).
// `index_bytes` is 0 for a draw of primitives; `extent` is what the index buffer holds from `indices` on.
inline void directICBEncodeDraw(DirectICBRecord& record, uint32_t primitive, uint32_t count, uint32_t instances,
                          uint32_t base_vertex, uint32_t base_instance, uint32_t index_bytes = 0, uint64_t indices = 0,
                          uint64_t extent = 0)
{
    constexpr uint32_t types[] = {9, 2, 3, 4, 6}; // pc_di_primtype of MTLPrimitiveType: points, lines, triangles
    const bool strip = primitive == 2 || primitive == 4;
    auto& to = record.operands;
    const uint32_t topology = types[std::min(primitive, 4u)] - types[0] + (index_bytes == 4 ? 0x400 : 0);
    to.plain = to.indexed = {};
    (index_bytes ? to.indexed : to.plain) = {topology, instances, count};
    to.restarts = index_bytes && strip;
    to.base_vertex = base_vertex;
    to.base_instance = base_instance;
    if (!index_bytes)
        return;
    to.restart_index = index_bytes == 4 ? UINT32_MAX : 0xffff;
    to.indices = indices;
    to.index_limit = uint32_t(std::min<uint64_t>(extent, UINT32_MAX) / index_bytes);
}

// Where a shader looks up the records of the indirect command buffer with a resource ID (records_address).
constexpr uint64_t directICBRecordsAddress(uint64_t id) { return UINT64_C(1) << 63 | id << 31; }
