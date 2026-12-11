/* SPDX-License-Identifier: MIT */
#pragma once

#ifdef __METAL_VERSION__
using BvhWord = uint;
#else
#include "piano_a830_direct.hpp"

namespace piano::a830::rt {
using BvhWord = uint32_t;
#endif

// GPU argument ABI. All offsets into scratch and AS storage are in words.
// Geometry descriptor offsets and strides are in bytes.
struct GpuBvhParameters {
    BvhWord count, kind, opaque, geometry_id;
    BvhWord data_offset, stride, index_kind, index_offset;
    BvhWord vertices, heap_bytes, index_count, refit;
    BvhWord bounds, raw_bounds, keys_in, keys_out;
    BvhWord leaf_first, first, level_count, child_first, child_count, child_bounds;
    BvhWord width, root, words, records;
    BvhWord destination_lo, destination_hi, source_lo, source_hi;
    BvhWord source_words, destination_words;
};

#ifndef __METAL_VERSION__

inline constexpr uint32_t gpu_bvh_threads = 64;

struct Sizes {
    size_t acceleration_structure_bytes;
    size_t build_scratch_bytes;
    size_t refit_scratch_bytes;
};

Sizes query_blas_sizes(uint32_t primitive_count);
Sizes query_tlas_sizes(uint32_t instance_count);

enum class GeometryKind : uint32_t { triangles, aabbs };
enum class IndexKind : uint32_t { none, uint16, uint32 };
enum class InstanceKind : uint32_t { indexed, indexed_user_id, indirect };

struct GpuGeometry {
    uint32_t count;
    GeometryKind kind = GeometryKind::triangles;
    size_t data_offset = 0;
    size_t stride = 12;
    IndexKind index_kind = IndexKind::none;
    size_t index_offset = 0;
    uint32_t geometry_id = 0;
    bool opaque = true;
};

struct GpuInstances {
    uint32_t count;
    InstanceKind kind = InstanceKind::indirect;
    size_t data_offset = 0;
    size_t stride = 72;
    // Indexed Metal descriptors address an array of 64-bit BLAS header IOVAs.
    size_t index_offset = 0;
    uint32_t index_count = 0;
};

// Slots in the pass ABI. A Direct binding must have dword-aligned length.
// In particular, reserve a padding halfword for a uint16 index array with
// an odd number of entries. The shader never uses that halfword as an index.
enum GpuBvhSlot : unsigned { bvh_scratch, bvh_dst, bvh_input, bvh_aux, bvh_params,
                             bvh_instance_indices, bvh_slot_count };

struct GpuBvhRange {
    uint64_t address = 0;
    size_t bytes = 0;
};

using GpuBvhRanges = std::array<GpuBvhRange, bvh_slot_count>;

enum class GpuBvhKernel : unsigned {
    geometry_bounds, instance_bounds, reduce, morton, merge,
    encode_geometry, encode_instances, encode_level, header, copy_grid, copy, count
};

struct GpuBvhPass {
    GpuBvhKernel kernel;
    uint32_t groups; // Zero dispatches indirectly from the scratch slot.
    uint32_t slots;
    GpuBvhParameters parameters;
};

using GpuBvhPlan = std::vector<GpuBvhPass>;

std::string_view gpu_bvh_entry(GpuBvhKernel kernel);

// Plans consume only buffer metadata. GPU content stays resident. The TLAS
// auxiliary range spans the referenced BLASes, with each ID naming an aligned
// header within that range. Indexed descriptors also bind the ID table. A
// GPU-detected invalid input leaves a zero compacted_size in the output header.
GpuBvhPlan plan_blas(const GpuGeometry& geometry, const GpuBvhRanges& ranges);
GpuBvhPlan plan_tlas(const GpuInstances& instances, const GpuBvhRanges& ranges);
// In-place refit uses a BLAS built by this builder and the original primitive
// count and geometry kind. Vertex and index storage can change.
GpuBvhPlan plan_blas_refit(const GpuGeometry& geometry, const GpuBvhRanges& ranges);
// Bind sizeof(Size) scratch bytes for the GPU-generated indirect grid. Copy
// uses the compacted extent, preserving TLAS child addresses.
GpuBvhPlan plan_as_copy(const GpuBvhRanges& ranges);

struct GpuBvhBuffer {
    Buffer buffer;
    size_t offset = 0;
    size_t bytes = 0;
};

class GpuBvhBuilder {
public:
    GpuBvhBuilder(Engine& engine, std::span<const std::byte> air);
    Fence gpu_build_blas(const GpuGeometry& geometry, GpuBvhBuffer data, GpuBvhBuffer indices,
                         GpuBvhBuffer scratch, GpuBvhBuffer destination);
    Fence gpu_build_tlas(const GpuInstances& instances, GpuBvhBuffer descriptors,
                         GpuBvhBuffer blas_heap, GpuBvhBuffer blas_indices,
                         GpuBvhBuffer scratch, GpuBvhBuffer destination);
    Fence gpu_refit_blas(const GpuGeometry& geometry, GpuBvhBuffer data, GpuBvhBuffer indices,
                         GpuBvhBuffer scratch, GpuBvhBuffer destination);
    Fence gpu_copy_as(GpuBvhBuffer source, GpuBvhBuffer destination);

private:
    using Buffers = std::array<GpuBvhBuffer, bvh_slot_count>;
    static GpuBvhRanges ranges(const Buffers& buffers);
    Fence submit(const GpuBvhPlan& plan, const Buffers& buffers);

    Engine& engine_;
    std::array<Pipeline, static_cast<unsigned>(GpuBvhKernel::count)> pipelines_;
};

} // namespace piano::a830::rt
#endif
