/* SPDX-License-Identifier: MIT */
#pragma once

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
};
static_assert(std::is_standard_layout_v<DirectICBRecord> && std::is_trivially_copyable_v<DirectICBRecord>);
static_assert(sizeof(DirectICBHeader) == 16 && sizeof(DirectICBRecord) == 2248 &&
              offsetof(DirectICBRecord, pipeline) == 8 && offsetof(DirectICBRecord, arguments) == 16 &&
              offsetof(DirectICBRecord, buffers) == 64 && offsetof(DirectICBRecord, threadgroup) == 2112 &&
              offsetof(DirectICBRecord, imageblock) == 2236 && offsetof(DirectICBRecord, state) == 2240);

// Where a shader looks up the records of the indirect command buffer with a resource ID (records_address).
constexpr uint64_t directICBRecordsAddress(uint64_t id) { return UINT64_C(1) << 63 | id << 31; }
