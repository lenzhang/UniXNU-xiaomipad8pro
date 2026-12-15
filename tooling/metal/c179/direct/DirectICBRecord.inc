/* SPDX-License-Identifier: MIT */
#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

inline constexpr uint32_t directICBLayoutVersion = 1;
inline constexpr size_t directICBBufferSlots = 31;

// Little-endian slot words. Reset changes resetGeneration immediately; a record
// is live only when its producer publishes a nonzero type for that generation.
// Strong resource owners are stored separately by the Direct object layer.
struct alignas(8) DirectICBRecord {
    uint32_t version = directICBLayoutVersion;
    uint32_t type;
    uint32_t barrier;
    uint32_t reserved;
    uint64_t resetGeneration;
    uint64_t commandGeneration;
    uint32_t offsets[2][directICBBufferSlots];
    uint32_t strides[directICBBufferSlots];
    uint32_t threadgroup[directICBBufferSlots];
    struct Size { uint64_t width, height, depth; };
    Size grid, local;
    struct { uint64_t origin[3], extent[3]; } stageIn;
    uint64_t imageWidth, imageHeight;
    uint32_t primitive, indexType;
    uint64_t start, count, instances, baseInstance, indexOffset;
    int64_t baseVertex;
    uint32_t cull, winding, fill, clip;
    float bias, scale, clamp;
    uint32_t padding;
};
static_assert(std::is_standard_layout_v<DirectICBRecord> && std::is_trivially_copyable_v<DirectICBRecord>);
static_assert(sizeof(DirectICBRecord) == 728 && offsetof(DirectICBRecord, resetGeneration) == 16 &&
              offsetof(DirectICBRecord, grid) == 528 && offsetof(DirectICBRecord, indexOffset) == 680 &&
              offsetof(DirectICBRecord, baseVertex) == 688);
