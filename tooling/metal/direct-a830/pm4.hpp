/* SPDX-License-Identifier: MIT */
#pragma once

#include "compiler.h"
#include "piano_a830_direct.hpp"
#include "tex/DirectTextureDescriptors.hpp"

#include <vector>

namespace piano::a830::detail {

struct GpuRange {
    uint64_t address = 0;
    uint64_t bytes = 0;

    bool contains(uint64_t start, uint64_t length, uint64_t alignment = 1) const;
};

struct Packet {
    bool register_write;
    uint32_t id;
    std::span<const uint32_t> payload;
};

// Consumes one canonical Gen8 PKT4 or PKT7 header and payload.
bool read_packet(std::span<const uint32_t>& words, Packet& packet);
// Lets host tests count actual decoder calls across an encode operation.
class CountPacketReads {
public:
    explicit CountPacketReads(uint64_t& count) noexcept;
    ~CountPacketReads();
    CountPacketReads(const CountPacketReads&) = delete;
    CountPacketReads& operator=(const CountPacketReads&) = delete;

private:
    uint64_t* previous_;
};


// Appends one Gen8 SP base register pair. Set indices are shared by the
// shader and the caller's descriptor tables.
void append_bindless_root(std::vector<uint32_t>& words, tex::BindPoint point,
                          uint32_t set, GpuRange table);

struct Dispatch {
    const piano_direct_shader& shader;
    Size groups;
    GpuRange preamble;
    GpuRange code;
    GpuRange argument_table;
    GpuRange parameters;
    GpuRange writeback;
    std::array<GpuRange, PIANO_DIRECT_BINDINGS> arguments;
    uint32_t tag;
    GpuRange root_table{};
    GpuRange indirect{};
    GpuRange air_data{};
    GpuRange descriptors{};
    GpuRange storage{};
    GpuRange ibo_table{};
    GpuRange private_memory{};
};

struct PrivateMemoryLayout {
    uint32_t per_item, per_sp;
    uint64_t bytes;
};
PrivateMemoryLayout private_memory_layout(const piano_direct_shader& shader);

// Limit the experiment to ordinary direct launches on both sides of a
// boundary. Keep the existing drains around the PS instrlen workaround,
// private scratch, ray queries and CP indirect parameter reads.
inline bool can_pipeline(const piano_direct_shader& shader, bool indirect)
{
    return !indirect && !shader.drain_tile_exports && !shader.private_item_units && !shader.uses_ray_intersection &&
           !shader.blas_slots && !shader.tlas_slots &&
           shader.instruction_units <= shader.instruction_cache_units;
}

struct DispatchFraming {
    bool first = true;
    bool last = true;
    bool dependency = false;
    // The caller has checked the preceding shader and all in-flight accesses.
    bool pipeline = false;
    // Only for direct CS -> CS. A pending storage image write may be UBWC.
    bool turnip = false;
    bool image_write = false;

    bool pipelined(const Dispatch& d) const
    {
        return pipeline && !first && !dependency && can_pipeline(d.shader, d.indirect.address != 0);
    }
};

using ArgumentTable = std::array<uint32_t, 4 * PIANO_DIRECT_BINDINGS>;
using AirData = std::array<uint32_t, PIANO_DIRECT_AIR_DATA_DWORDS>;
using IboTable = std::array<tex::TextureDescriptor, PIANO_DIRECT_BINDINGS>;
// metal2vulkan RootTable: null, sink, Metal slots, then sorted resident ranges.
struct RootTable {
    using Entry = std::array<uint64_t, 4>;
    static constexpr unsigned first_resident = 2 + PIANO_DIRECT_BINDINGS;
    std::array<Entry, first_resident + PIANO_DIRECT_BINDINGS> entries{};
    std::array<std::byte, 32> sink{};
};
ArgumentTable pack_arguments(const Dispatch& dispatch);
ArgumentTable pack_storage_arguments(const Dispatch& dispatch);
bool isam_range(GpuRange range, unsigned prefix_words = 0);
bool isam_range(GpuRange range, const piano_direct_shader& shader, unsigned slot);
IboTable pack_ibo_table(const Dispatch& dispatch);
RootTable pack_roots(const Dispatch& dispatch);
// Records of an indirect command buffer, which a shader finds at `guest` and not at their GPU address.
struct RecordsRange {
    uint64_t guest;
    GpuRange range;
};
void append_resident_ranges(RootTable&, std::vector<GpuRange>&, std::vector<RecordsRange>, std::byte*);
std::vector<uint32_t> build_preamble();
std::vector<uint32_t> build_dispatch(const Dispatch& dispatch);
// Packed values from one ordinary direct CS launch in this primary IB.
// No descriptor contents, UBOs or launch dimensions are inherited.
struct ComputeState {
    std::array<uint64_t, 17> values{};
    bool valid = false;
};
ComputeState append_dispatch(std::vector<uint32_t>& words, const Dispatch& dispatch, DispatchFraming framing,
                             const ComputeState& previous = {});
void append_blit_call(std::vector<uint32_t>& words, GpuRange ib, GpuRange preamble,
                      GpuRange writeback, uint32_t tag, DispatchFraming framing);
bool validate_preamble(std::span<const uint32_t> words);
bool validate_dispatch(std::span<const uint32_t> words, const Dispatch& dispatch,
                       std::span<const uint32_t> argument_table, DispatchFraming framing = {},
                       const ComputeState& previous = {});

} // namespace piano::a830::detail
