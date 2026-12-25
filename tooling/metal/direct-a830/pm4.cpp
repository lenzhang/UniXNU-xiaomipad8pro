/* SPDX-License-Identifier: MIT
 * Compute state follows Mesa's tu_init_hw, tu6_emit_cs_config and tu_dispatch.
 * Register packing is generated from the Mesa XML for the pinned revision.
 */
#include "pm4.hpp"
#include "PianoGpuInputs.h"
#include "rt/ray_query.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <limits>
#include <stdexcept>

#include "RegisterPack.hpp"
#include "render/DirectStreamState.hpp"

namespace piano::a830::detail {

PrivateMemoryLayout private_memory_layout(const piano_direct_shader& shader)
{
    if (!shader.private_item_units)
        return {};
    static const auto info = [] {
        const fd_dev_id id{.chip_id = PIANO_GPU_CHIP_ID};
        return fd_dev_info(&id);
    }();
    const uint32_t item = uint32_t(shader.private_item_units) * 512;
    uint32_t per_sp = (item * info.fibers_per_sp + 4095) & ~4095u;
    // As in Turnip's tu_setup_pvtmem: the first A8xx generation addresses per-wave memory as if waves had 128 fibers.
    if (shader.private_per_wave && info.props.double_pvtmem_size_quirk)
        per_sp *= 2;
    return {item, per_sp, uint64_t(per_sp) * info.num_sp_cores};
}

namespace {

constexpr unsigned unused_regid = 63 * 4;
constexpr unsigned max_ib_dwords = 0xfffff;
constexpr uint64_t address_limit = UINT64_C(1) << 48;
constexpr uint64_t isam_element_bytes = 2; // Gen8 isam.v shares R16_UINT for 16- and 32-bit loads.

uint32_t low(uint64_t address) { return uint32_t(address); }
uint32_t high(uint64_t address) { return uint32_t(address >> 32); }

constexpr uint32_t br_compute = CP_THREAD_CONTROL_0_THREAD(CP_SET_THREAD_BR) |
                                 CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE;
constexpr uint32_t marker = A8XX_CP_SET_MARKER_0_MODE(RM6_COMPUTE);
constexpr uint32_t cache_clean_timestamp =
    CP_EVENT_WRITE7_0_EVENT(CACHE_CLEAN) | CP_EVENT_WRITE7_0_WRITE_ENABLED |
    CP_EVENT_WRITE7_0_WRITE_SRC(EV_WRITE_USER_32B) | CP_EVENT_WRITE7_0_WRITE_DST(EV_DST_RAM);

class Writer {
public:
    void pkt7(uint32_t opcode, std::span<const uint32_t> payload)
    {
        words.push_back(pm4_pkt7_hdr(opcode, payload.size()));
        words.insert(words.end(), payload.begin(), payload.end());
    }

    void pkt7(uint32_t opcode, std::initializer_list<uint32_t> payload)
    {
        pkt7(opcode, std::span(payload));
    }

    void reg(fd_reg_pair pair)
    {
        words.push_back(pm4_pkt4_hdr(pair.reg, pair.is_address ? 2 : 1));
        words.push_back(low(pair.value));
        if (pair.is_address)
            words.push_back(high(pair.value));
    }

    std::vector<uint32_t>& words;
};

class Reader {
public:
    explicit Reader(std::span<const uint32_t> words) : words_(words) {}

    bool pkt7(uint32_t opcode, std::span<const uint32_t> payload)
    {
        Packet packet{};
        return read_packet(words_, packet) && !packet.register_write && packet.id == opcode &&
               std::ranges::equal(packet.payload, payload);
    }

    bool pkt7(uint32_t opcode, std::initializer_list<uint32_t> payload)
    {
        return pkt7(opcode, std::span(payload));
    }

    bool words(std::span<const uint32_t> expected)
    {
        if (words_.size() < expected.size() || !std::ranges::equal(words_.first(expected.size()), expected))
            return false;
        words_ = words_.subspan(expected.size());
        return true;
    }

    bool reg(fd_reg_pair pair)
    {
        Packet packet{};
        std::array data{low(pair.value), high(pair.value)};
        return read_packet(words_, packet) && packet.register_write && packet.id == pair.reg &&
               std::ranges::equal(packet.payload, std::span(data).first(pair.is_address ? 2 : 1));
    }

    bool empty() const { return words_.empty(); }

private:
    std::span<const uint32_t> words_;
};

constexpr uint32_t event_word(vgt_event_type event)
{
    return CP_EVENT_WRITE7_0_EVENT(event);
}

// tu_init_hw's static block (render/DirectStreamState.hpp), which Turnip writes for compute-only
// command buffers too: a compute stream starts from the reference's state, not from what the
// previous client left (TPL1_MODE_CNTL, read by every texture fetch, among it). Only the registers,
// on BR, which the preamble has selected and compute runs on. The preamble is an IB2 that BV does
// not enter, because IB1 selected BR first (timing endpoints): selecting both threads here waits for
// BV for ever and hangs the GPU (StreamWalk.hpp).
std::vector<uint32_t> compute_stream_state()
{
    std::vector<uint32_t> words;
    render::append_stream_registers(words);
    return words;
}

auto compute_state_update()
{
    return SP_UPDATE_CNTL(A8XX, .cs_state = true);
}

auto compute_mode()
{
    return A6XX_SP_MODE_CNTL(.constant_demotion_enable = true, .isammode = ISAMMODE_GL);
}

// Mesa 38c71656bed, ir3_cs_z_column_order. Z column order launches all
// workgroups along z of one (x, y) back to back, which keeps data shared by
// neighbouring slices in the cache. A shader that writes a 3D or array image
// goes slice by slice when a workgroup spans several slices or a slice is
// small, so that neighbouring texels of a UBWC block are written together.
bool z_column_order(const Dispatch& d)
{
    const auto& l = d.shader.local;
    if (!d.shader.writes_3d_image)
        return true;
    if (l[2] > 1)
        return false;
    if (d.indirect.address)
        return true; // the group count is not known
    return uint64_t(d.groups[0]) * l[0] * (uint64_t(d.groups[1]) * l[1]) > 16384;
}

// Mesa be1c90639d6, ir3_cs_wg_tile_height. In slice order a tile is a multiple
// of 16 invocations tall and lines up with the UBWC macrotiles.
uint32_t workgroup_tile_height(uint32_t local_y, bool z_column)
{
    if (z_column)
        return local_y % 8 == 0 ? 3 : local_y % 4 == 0 ? 5 : local_y % 2 == 0 ? 9 : 17;
    return 16u >> std::min(std::countr_zero(local_y), 4);
}

auto shader_registers(const Dispatch& d)
{
    const auto& v = d.shader;
    const auto scratch = private_memory_layout(v);
    const auto wave = v.supports_double_threadsize && !v.double_threadsize ? THREAD64 : THREAD128;
    const auto const_mode = v.constlen > 256 ? CONSTLEN_512 :
                            v.constlen > 192 ? CONSTLEN_256 :
                            v.constlen > 128 ? CONSTLEN_192 : CONSTLEN_128;
    const uint32_t shared = std::max((int(v.shared_bytes) - 1) / 1024, 1);
    const bool z_column = z_column_order(d);
    return std::array{
        SP_CS_CONST_CONFIG(A8XX, .constlen = v.constlen, .enabled = true),
        A6XX_SP_CS_CONFIG(.bindless_tex = bool(v.bindless_textures),
                          .bindless_samp = bool(v.bindless_samplers),
                          .bindless_uav = bool(v.bindless_images), .enabled = true),
        A6XX_SP_CS_CNTL_0(.halfregfootprint = v.half_regs, .fullregfootprint = v.full_regs,
                        .branchstack = v.branchstack, .threadsize = wave,
                        .computerrmodeen = bool(v.round_robin), .earlypreamble = bool(v.early_preamble),
                        .mergedregs = bool(v.merged_regs)),
        A6XX_SP_CS_INSTR_SIZE(v.instruction_units),
        A6XX_SP_CS_PROGRAM_COUNTER_OFFSET(0),
        pack_A6XX_SP_CS_BASE({.qword = d.code.address}),
        A6XX_SP_CS_PVT_MEM_PARAM(.memsizeperitem = scratch.per_item),
        pack_A6XX_SP_CS_PVT_MEM_BASE({.qword = d.private_memory.address}),
        A6XX_SP_CS_PVT_MEM_SIZE(.totalpvtmemsize = scratch.per_sp, .perwavememlayout = bool(v.private_per_wave)),
        A6XX_SP_CS_PVT_MEM_STACK_OFFSET(.offset = scratch.per_sp),
        SP_CS_VGS_CNTL(A8XX, 0),
        A6XX_SP_CS_CNTL_1(.shared_size = shared, .constantrammode = const_mode),
        SP_CS_WGE_CNTL(A8XX, .linearlocalidregid = unused_regid, .threadsize = wave,
                      .workgrouprastorderzfirsten = z_column, .wgtilewidth = 4,
                      .wgtileheight = workgroup_tile_height(v.local[1], z_column)),
        SP_PS_WAVE_CNTL(A8XX, .threadsize = THREAD64),
        A6XX_SP_CS_WIE_CNTL_0(.wgidconstid = v.workgroup_id, .wgsizeconstid = unused_regid,
                            .wgoffsetconstid = unused_regid, .localidregid = v.local_id),
        SP_CS_WIE_CNTL_1(A8XX, .linearlocalidregid = unused_regid, .threadsize = wave,
                        .workitemrastorder = v.linear_dispatch
                             ? WORKITEMRASTORDER_LINEAR : WORKITEMRASTORDER_TILED),
        SP_CS_HYSTERESIS(A8XX, 0),
    };
}

auto dispatch_dimensions(const Dispatch& d)
{
    // For dispatchThreads, the engine supplies a box of complete physical
    // groups with the shader specialized to that box's local size.
    const auto& l = d.shader.local;
    const auto& g = d.groups;
    return std::array{
        SP_CS_NDRANGE_0(A8XX, .kerneldim = 3, .localsizex = l[0] - 1u,
                       .localsizey = l[1] - 1u, .localsizez = l[2] - 1u),
        SP_CS_NDRANGE_1(A8XX, .globalsize_x = l[0] * g[0]),
        SP_CS_NDRANGE_2(A8XX, .globaloff_x = 0),
        SP_CS_NDRANGE_3(A8XX, .globalsize_y = l[1] * g[1]),
        SP_CS_NDRANGE_4(A8XX, .globaloff_y = 0),
        SP_CS_NDRANGE_5(A8XX, .globalsize_z = l[2] * g[2]),
        SP_CS_NDRANGE_6(A8XX, .globaloff_z = 0),
        SP_CS_NDRANGE_7(A8XX, .localsizex = l[0] - 1u, .localsizey = l[1] - 1u,
                       .localsizez = l[2] - 1u),
    };
}

bool upload_span(GpuRange range, uint64_t address, uint32_t bytes)
{
    return bytes && range.contains(address, (uint64_t(bytes) + 15) & ~UINT64_C(15), 16);
}

bool valid_layout(const Dispatch& d)
{
    const auto& v = d.shader;
    if (d.preamble.bytes % 4 || d.preamble.bytes / 4 > max_ib_dwords ||
        !d.preamble.contains(d.preamble.address, d.preamble.bytes, 4) ||
        !d.code.contains(d.code.address, v.binary_bytes, 128) ||
        !d.writeback.contains(d.writeback.address, sizeof(uint32_t), 4) || !d.tag)
        return false;
    const auto scratch = private_memory_layout(v);
    if (v.private_per_wave > 1 || (v.private_item_units && !std::has_single_bit(v.private_item_units)) ||
        scratch.per_sp >= (1u << 30) ||
        (scratch.bytes ? !d.private_memory.contains(d.private_memory.address, scratch.bytes, 32) :
                         (v.private_per_wave || d.private_memory.address || d.private_memory.bytes)))
        return false;

    for (unsigned axis = 0; axis < 3; ++axis)
        if (!v.local[axis] || v.local[axis] > 1024 || (!d.indirect.address &&
            (!d.groups[axis] ||
             uint64_t(v.local[axis]) * d.groups[axis] > std::numeric_limits<uint32_t>::max())))
            return false;
    if (d.indirect.address && !d.indirect.contains(d.indirect.address, sizeof(Size), 4))
        return false;
    if (((v.bindless_textures && !v.isam_bindings) || v.bindless_samplers || v.bindless_images ||
         d.descriptors.address) &&
        (d.descriptors.bytes % 64 || !d.descriptors.contains(d.descriptors.address, d.descriptors.bytes, 64)))
        return false;
    if ((v.isam_bindings & (~v.bindings | v.writes)) || (v.isam_byte_bindings & ~v.isam_bindings) ||
        (v.isam_bindings && !d.ibo_table.contains(d.ibo_table.address,
                           std::popcount(v.isam_bindings) * sizeof(tex::TextureDescriptor), 64)))
        return false;

    const unsigned argument_dwords = v.storage_dwords ? 0 : 4 * std::bit_width(v.bindings);
    // Descriptor-only AIR may use the immutable null record for guarded reads.
    const bool null_root = v.storage_dwords && v.argument_dwords == 2 && !v.root_dwords;
    if ((!v.uses_root_table && v.argument_dwords != argument_dwords) ||
        (v.uses_root_table &&
         ((v.argument_dwords != 2 && (v.argument_dwords || !v.root_dwords)) ||
          !d.root_table.contains(d.root_table.address, sizeof(RootTable), 32) ||
          (!v.physical_spirv && !v.uses_ray_intersection && !null_root))) ||
        (v.root_dwords && !upload_span(d.root_table, d.root_table.address, v.root_dwords * 4)) ||
        (v.argument_dwords &&
         !upload_span(d.argument_table, d.argument_table.address, v.argument_dwords * 4)) ||
        (v.storage_dwords &&
         (v.storage_dwords > std::tuple_size_v<ArgumentTable> ||
          !upload_span(d.storage, d.storage.address, v.storage_dwords * 4))) ||
        (v.air_data_dwords &&
         !upload_span(d.air_data, d.air_data.address, v.air_data_dwords * 4)) ||
        (v.constant_ubo >= 0 &&
         !upload_span(d.code, d.code.address + v.constant_data_offset, v.constant_data_bytes)) ||
        (v.driver_ubo >= 0 &&
         !upload_span(d.parameters, d.parameters.address, v.driver_dwords * 4)))
        return false;

    for (unsigned i = 0; i < d.arguments.size(); ++i) {
        const auto range = d.arguments[i];
        if ((v.isam_bindings & (1u << i)) && !isam_range(range, v, i))
            return false;
        if ((v.bindings & (1u << i)) &&
            (range.bytes > UINT32_MAX ||
             !range.contains(range.address, range.bytes)))
            return false;
    }
    return true;
}

uint32_t load_state(a6xx_state_type type, uint32_t slot, uint32_t units)
{
    return CP_LOAD_STATE6_0_DST_OFF(slot) | CP_LOAD_STATE6_0_STATE_TYPE(type) |
           CP_LOAD_STATE6_0_STATE_SRC(SS6_DIRECT) | CP_LOAD_STATE6_0_STATE_BLOCK(SB6_CS_SHADER) |
           CP_LOAD_STATE6_0_NUM_UNIT(units);
}

auto ubo_payload(uint32_t slot, uint64_t address, uint32_t bytes)
{
    const uint32_t size_vec4 = (bytes + 15) / 16;
    return std::array{load_state(ST6_UBO, slot, 1), 0u, 0u,
                      low(address), high(address) | A6XX_UBO_1_SIZE(size_vec4)};
}

auto ibo_payload(unsigned count)
{
    // Turnip's Gen8 compute SSBO prefetch (tu6_emit_load_state).
    constexpr uint32_t control = CP_LOAD_STATE6_0_STATE_TYPE(ST6_UAV) |
                                 CP_LOAD_STATE6_0_STATE_SRC(SS6_BINDLESS) |
                                 CP_LOAD_STATE6_0_STATE_BLOCK(SB6_CS_SHADER);
    return std::array{control | CP_LOAD_STATE6_0_NUM_UNIT(count),
                      uint32_t(PIANO_DIRECT_STORAGE_SET) << 28, 0u};
}

auto indirect_driver_copy(const Dispatch& d, unsigned axis)
{
    const uint64_t dst = d.parameters.address + axis * sizeof(uint32_t);
    const uint64_t src = d.indirect.address + axis * sizeof(uint32_t);
    return std::array{0u, low(dst), high(dst), low(src), high(src)};
}

auto indirect_dispatch(const Dispatch& d)
{
    const auto& l = d.shader.local;
    return std::array{0u, low(d.indirect.address), high(d.indirect.address),
                      A5XX_CP_EXEC_CS_INDIRECT_3_LOCALSIZEX(l[0] - 1u) |
                      A5XX_CP_EXEC_CS_INDIRECT_3_LOCALSIZEY(l[1] - 1u) |
                      A5XX_CP_EXEC_CS_INDIRECT_3_LOCALSIZEZ(l[2] - 1u)};
}

fd_reg_pair bindless_root(tex::BindPoint point, uint32_t set, uint64_t heap)
{
    // Gen8 fetches bindless descriptors on demand through SP.
    if (point == tex::BindPoint::Graphics)
        return __SP_GFX_BINDLESS_BASE_DESCRIPTOR<A8XX>(set, {.desc_size = BINDLESS_DESCRIPTOR_64B, .qword = heap});
    return __SP_CS_BINDLESS_BASE_DESCRIPTOR<A8XX>(set, {.desc_size = BINDLESS_DESCRIPTOR_64B, .qword = heap});
}

} // namespace

void append_bindless_root(std::vector<uint32_t>& words, tex::BindPoint point,
                          uint32_t set, GpuRange table)
{
    constexpr uint64_t stride = sizeof(tex::TextureDescriptor);
    if (set >= 8 || !table.address || table.address % stride || !table.bytes ||
        table.bytes % stride || table.address >= address_limit ||
        table.bytes > address_limit - table.address)
        throw std::invalid_argument("invalid A830 bindless table range or set");
    Writer{words}.reg(bindless_root(point, set, table.address));
}

ArgumentTable pack_arguments(const Dispatch& d)
{
    ArgumentTable table{};
    if (d.shader.uses_root_table) {
        table[0] = low(d.root_table.address);
        table[1] = high(d.root_table.address);
        return table;
    }
    return pack_storage_arguments(d);
}

ArgumentTable pack_storage_arguments(const Dispatch& d)
{
    ArgumentTable table{};
    for (unsigned i = 0; i < d.arguments.size(); ++i) {
        if (!(d.shader.bindings & (1u << i)))
            continue;
        const GpuRange arg = d.arguments[i];
        if (!(d.shader.isam_bindings & (1u << i))) {
            table[4 * i] = low(arg.address);
            table[4 * i + 1] = high(arg.address);
        }
        table[4 * i + 2] = uint32_t(arg.bytes);
    }
    return table;
}

bool isam_range(GpuRange range, unsigned prefix_words)
{
    // Scalar ISAM clamps failed reads to the first word. Shorter Metal
    // views still dispatch through the checked streaming fallback.
    return range.bytes >= sizeof(uint32_t) && range.bytes / sizeof(uint32_t) >= prefix_words &&
           range.bytes <= isam_element_bytes * tex::max_typed_buffer_elements &&
           range.contains(range.address, range.bytes, 4);
}

bool isam_range(GpuRange range, const piano_direct_shader& shader, unsigned slot)
{
    return isam_range(range, shader.isam_prefix_words[slot]) &&
           (!(shader.isam_byte_bindings & (1u << slot)) || range.bytes % sizeof(uint32_t) == 0);
}

IboTable pack_ibo_table(const Dispatch& d)
{
    IboTable table{};
    unsigned slot = 0;
    for (unsigned i = 0; i < d.arguments.size(); ++i) {
        if (!(d.shader.isam_bindings & (1u << i)))
            continue;
        const auto range = d.arguments[i];
        if (!isam_range(range, d.shader, i))
            throw std::invalid_argument("buffer range is outside the Gen8 ISAM descriptor limits");
        table[slot++] = tex::pack_typed_buffer(
            {.format = tex::Format::r16_uint, .element_count = uint32_t(range.bytes / isam_element_bytes)},
            {range.address, range.bytes});
    }
    return table;
}

RootTable pack_roots(const Dispatch& d)
{
    RootTable table{};
    std::array<GpuRange, PIANO_DIRECT_BINDINGS> resident{};
    unsigned count = 0;
    for (unsigned i = 0; i < d.arguments.size(); ++i) {
        if (!(d.shader.bindings & (1u << i)))
            continue;
        const auto range = d.arguments[i];
        const uint32_t bit = 1u << i;
        const unsigned kind = d.shader.blas_slots & bit ? PIANO_RT_BLAS :
                              d.shader.tlas_slots & bit ? PIANO_RT_TLAS : 0;
        table.entries[PIANO_ROOT_FIRST_SLOT + i] = {range.address, range.address, range.bytes, kind};
        // Keep BVH storage outside Metal's writable buffer-address lookup.
        if (!kind)
            resident[count++] = range;
    }
    std::sort(resident.begin(), resident.begin() + count,
              [](const GpuRange& a, const GpuRange& b) { return a.address < b.address; });

    // The translator's dynamic lookup expects sorted, disjoint guest ranges.
    // Host and guest share the same IOVA, so overlapping aliases can be merged.
    unsigned end = RootTable::first_resident;
    for (unsigned i = 0; i < count; ++i) {
        const auto range = resident[i];
        if (end != RootTable::first_resident) {
            auto& previous = table.entries[end - 1];
            if (range.address < previous[1] + previous[2]) {
                previous[2] = std::max(previous[2], range.address + range.bytes - previous[1]);
                continue;
            }
        }
        table.entries[end++] = {range.address, range.address, range.bytes, 0};
    }
    table.entries[1] = {d.root_table.address + offsetof(RootTable, sink),
                        RootTable::first_resident, end - RootTable::first_resident, 0};
    return table;
}

// Keep the fixed UBO prefix (including the sink) at its original offsets.
// A dynamically sized directory follows it only for indirect residency.
void append_resident_ranges(RootTable& table, std::vector<GpuRange>& ranges, std::vector<RecordsRange> records,
                            std::byte* tail)
{
    auto& sink = table.entries[1];
    for (size_t i = 0; i < sink[2]; ++i) {
        auto& entry = table.entries[RootTable::first_resident + i];
        ranges.push_back({entry[0], entry[2]});
        entry = {};
    }
    std::ranges::sort(ranges, {}, &GpuRange::address);
    size_t count = 0;
    for (const auto range : ranges) {
        if (count && range.address < ranges[count-1].address + ranges[count-1].bytes) {
            auto& prev = ranges[count-1];
            prev.bytes = std::max(prev.bytes, range.address + range.bytes - prev.address);
        } else {
            ranges[count++] = range;
        }
    }
    // Every records address is above every GPU address, and one records range never joins another.
    std::ranges::sort(records, {}, &RecordsRange::guest);
    const auto same = std::ranges::unique(records, {}, &RecordsRange::guest);
    records.erase(same.begin(), same.end());
    sink[1] = sizeof(RootTable) / sizeof(RootTable::Entry);
    sink[2] = count + records.size();
    for (size_t i = 0; i < count; ++i) {
        const auto range = ranges[i];
        const RootTable::Entry entry{range.address, range.address, range.bytes, 0};
        std::memcpy(tail + i * sizeof(entry), &entry, sizeof(entry));
    }
    for (size_t i = 0; i < records.size(); ++i) {
        const RootTable::Entry entry{records[i].range.address, records[i].guest, records[i].range.bytes, 0};
        std::memcpy(tail + (count + i) * sizeof(entry), &entry, sizeof(entry));
    }
}

bool GpuRange::contains(uint64_t start, uint64_t length, uint64_t alignment) const
{
    return start != 0 && alignment && start % alignment == 0 && start >= address && length &&
           start < address_limit && length <= address_limit - start &&
           start - address < bytes && length <= bytes - (start - address);
}

static thread_local uint64_t* packet_read_count;

CountPacketReads::CountPacketReads(uint64_t& count) noexcept : previous_(packet_read_count)
{
    packet_read_count = &count;
}

CountPacketReads::~CountPacketReads()
{
    packet_read_count = previous_;
}

bool read_packet(std::span<const uint32_t>& words, Packet& packet)
{
    if (packet_read_count)
        ++*packet_read_count;
    if (words.empty())
        return false;
    const uint32_t header = words.front();
    uint32_t count = 0;
    const auto odd = [](uint32_t field, uint32_t parity) {
        return (std::popcount(field) + parity) % 2 == 1;
    };

    if (header >> 28 == 4) {
        packet.register_write = true;
        packet.id = (header >> 8) & 0x3ffff;
        count = header & 0x7f;
        if ((header & 0x04000000) || count == 0 ||
            count > 0x40000 - packet.id ||
            !odd(packet.id, (header >> 27) & 1) || !odd(count, (header >> 7) & 1))
            return false;
    } else if (header >> 28 == 7) {
        packet.register_write = false;
        packet.id = (header >> 16) & 0x7f;
        count = header & 0x3fff;
        if ((header & 0x0f004000) != 0 ||
            !odd(packet.id, (header >> 23) & 1) || !odd(count, (header >> 15) & 1))
            return false;
    } else {
        return false;
    }

    if (count >= words.size())
        return false;
    packet.payload = words.subspan(1, count);
    words = words.subspan(1 + count);
    return true;
}


std::vector<uint32_t> build_preamble()
{
    std::vector<uint32_t> words;
    Writer out{words};
    out.pkt7(CP_THREAD_CONTROL, {br_compute});
    out.pkt7(CP_EVENT_WRITE7, {event_word(CACHE_INVALIDATE7)});
    // Match tu_init_hw: finish the cache event before touching SP state.
    out.pkt7(CP_WAIT_FOR_IDLE, {});
    const auto block = compute_stream_state();
    words.insert(words.end(), block.begin(), block.end());
    out.reg(compute_state_update());
    out.pkt7(CP_WAIT_FOR_IDLE, {});
    out.pkt7(CP_SET_DRAW_STATE, {CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS, 0, 0});
    out.pkt7(CP_SET_AMBLE, {0, 0, CP_SET_AMBLE_2_TYPE(PREAMBLE_AMBLE_TYPE)});
    out.pkt7(CP_SET_AMBLE, {0, 0, CP_SET_AMBLE_2_TYPE(POSTAMBLE_AMBLE_TYPE)});
    return words;
}

bool validate_preamble(std::span<const uint32_t> words)
{
    Reader in(words);
    if (!in.pkt7(CP_THREAD_CONTROL, {br_compute}) ||
        !in.pkt7(CP_EVENT_WRITE7, {event_word(CACHE_INVALIDATE7)}) ||
        !in.pkt7(CP_WAIT_FOR_IDLE, {}) ||
        !in.words(compute_stream_state()) || !in.reg(compute_state_update()))
        return false;
    return in.pkt7(CP_WAIT_FOR_IDLE, {}) &&
           in.pkt7(CP_SET_DRAW_STATE, {CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS, 0, 0}) &&
           in.pkt7(CP_SET_AMBLE, {0, 0, CP_SET_AMBLE_2_TYPE(PREAMBLE_AMBLE_TYPE)}) &&
           in.pkt7(CP_SET_AMBLE, {0, 0, CP_SET_AMBLE_2_TYPE(POSTAMBLE_AMBLE_TYPE)}) &&
           in.empty();
}

std::vector<uint32_t> build_dispatch(const Dispatch& d)
{
    std::vector<uint32_t> words;
    append_dispatch(words, d, {});
    return words;
}

static void begin_batch_work(Writer& out, GpuRange preamble, DispatchFraming framing, bool pipelined,
                             bool indirect = false)
{
    if (framing.first) {
        out.pkt7(CP_INDIRECT_BUFFER, {low(preamble.address), high(preamble.address),
                                     A5XX_CP_INDIRECT_BUFFER_2_IB_SIZE(preamble.bytes / 4)});
    } else if (!pipelined) {
        // tu_flush_for_access: a UCHE producer and consumer share the L2.
        // Keep the A830 UBWC workaround for potentially compressed stores.
        if (framing.dependency && (!framing.turnip || framing.image_write))
            out.pkt7(CP_EVENT_WRITE7, {event_word(CACHE_CLEAN)});
        if (framing.dependency) {
            if (framing.turnip) {
                // tu6_emit_flushes: WFI orders this register-like invalidate.
                // The separate stage WFI below follows it, as on A8XX.
                out.pkt7(CP_WAIT_FOR_IDLE, {});
                out.pkt7(CP_CCHE_INVALIDATE, {});
            } else {
                out.pkt7(CP_EVENT_WRITE7, {event_word(CACHE_INVALIDATE7)});
            }
        }
        out.pkt7(CP_WAIT_FOR_IDLE, {});
        // An indirect dispatch waits for ME right before CP_EXEC_CS_INDIRECT.
        if (!framing.turnip && !indirect)
            out.pkt7(CP_WAIT_FOR_ME, {});
    }
}

static void end_batch_work(Writer& out, GpuRange writeback, uint32_t tag)
{
    out.pkt7(CP_EVENT_WRITE7, {event_word(CACHE_FLUSH7)});
    out.pkt7(CP_EVENT_WRITE7, {cache_clean_timestamp, low(writeback.address), high(writeback.address), tag});
}

void append_blit_call(std::vector<uint32_t>& words, GpuRange ib, GpuRange preamble,
                      GpuRange writeback, uint32_t tag, DispatchFraming framing)
{
    if (ib.bytes % 4 || ib.bytes / 4 > max_ib_dwords || !ib.contains(ib.address, ib.bytes, 4) ||
        (ib.address >> 32) != ((ib.address + ib.bytes - 1) >> 32))
        throw std::invalid_argument("Direct blit IB exceeds the Gen8 indirect buffer limits");
    Writer out{words};
    framing.turnip = false; // Nested blit IB, outside the compute cache domain.
    begin_batch_work(out, preamble, framing, false);
    out.pkt7(CP_INDIRECT_BUFFER, {low(ib.address), high(ib.address),
                                 A5XX_CP_INDIRECT_BUFFER_2_IB_SIZE(ib.bytes / 4)});
    if (framing.last)
        end_batch_work(out, writeback, tag);
}

ComputeState append_dispatch(std::vector<uint32_t>& words, const Dispatch& d, DispatchFraming framing,
                             const ComputeState& previous)
{
    if (!valid_layout(d))
        throw std::invalid_argument("A830 dispatch dimensions or GPU addresses are out of range");

    Writer out{words};
    // A8XX indirect reads have no implicit ME wait (the CP_WAIT_FOR_ME is
    // right before CP_EXEC_CS_INDIRECT). Publish even if an earlier CS
    // dependency consumed the hazard but kept dirty UCHE lines.
    if (framing.turnip && d.indirect.address) {
        framing.turnip = false;
        framing.dependency = true;
    }
    const bool pipelined = framing.pipelined(d);
    begin_batch_work(out, d.preamble, framing, pipelined, d.indirect.address != 0);
    if (!pipelined)
        out.reg(compute_mode());
    // A8XX SP_UPDATE_CNTL clears pending LOAD_STATE6 loads (a6xx.xml).
    // Always issue it. tu6_emit_cs_config binds ordinary context registers
    // separately from tu_dispatch's per-launch constants and NDRANGE.
    // Compare the packed fields, including both halves of each address.
    out.reg(SP_UPDATE_CNTL(A8XX, .cs_state = true));
    ComputeState next;
    next.valid = !framing.last && can_pipeline(d.shader, d.indirect.address != 0);
    const auto regs = shader_registers(d);
    static_assert(regs.size() == next.values.size());
    for (size_t i = 0; i < regs.size(); ++i) {
        next.values[i] = regs[i].value;
        if (!pipelined || !previous.valid || previous.values[i] != regs[i].value)
            out.reg(regs[i]);
    }
    if (d.descriptors.address)
        append_bindless_root(words, tex::BindPoint::Compute, 0, d.descriptors);

    const auto& v = d.shader;
    if (v.isam_bindings)
        append_bindless_root(words, tex::BindPoint::Compute, PIANO_DIRECT_STORAGE_SET, d.ibo_table);
    // Gen8 SP_UPDATE_CNTL has no bindless bits. A recycled table can have
    // the same base and different contents. Invalidate after both roots
    // and before any prefetch (Mesa c88b6ebd, tu6_emit_flushes).
    if (d.descriptors.address || v.isam_bindings)
        out.reg(A6XX_SP_CS_BINDLESS_INVALIDATE(1));
    if (v.isam_bindings)
        out.pkt7(CP_LOAD_STATE6_FRAG, ibo_payload(std::popcount(v.isam_bindings)));
    if (v.constant_ubo >= 0)
        out.pkt7(CP_LOAD_STATE6_FRAG, ubo_payload(v.constant_ubo, d.code.address +
                                                 v.constant_data_offset, v.constant_data_bytes));
    if (v.driver_ubo >= 0) {
        if (d.indirect.address) {
            for (unsigned axis = 0; axis < 3; ++axis)
                out.pkt7(CP_MEM_TO_MEM, indirect_driver_copy(d, axis));
            out.pkt7(CP_WAIT_MEM_WRITES, {});
            out.pkt7(CP_EVENT_WRITE7, {event_word(CACHE_INVALIDATE7)});
            out.pkt7(CP_WAIT_FOR_IDLE, {});
        }
        out.pkt7(CP_LOAD_STATE6_FRAG, ubo_payload(v.driver_ubo, d.parameters.address,
                                                 v.driver_dwords * 4));
    }
    if (v.argument_dwords)
        out.pkt7(CP_LOAD_STATE6_FRAG, ubo_payload(PIANO_DIRECT_ARGUMENT_UBO,
                                                 d.argument_table.address, v.argument_dwords * 4));
    if (v.air_data_dwords)
        out.pkt7(CP_LOAD_STATE6_FRAG, ubo_payload(PIANO_DIRECT_AIR_UBO,
                                                 d.air_data.address, v.air_data_dwords * 4));
    if (v.storage_dwords)
        out.pkt7(CP_LOAD_STATE6_FRAG, ubo_payload(PIANO_DIRECT_AIR_STORAGE_UBO,
                                                 d.storage.address, v.storage_dwords * 4));
    if (v.root_dwords)
        out.pkt7(CP_LOAD_STATE6_FRAG, ubo_payload(PIANO_DIRECT_AIR_ROOT_UBO,
                                                 d.root_table.address, v.root_dwords * 4));

    const bool long_shader = v.instruction_units > v.instruction_cache_units;
    if (long_shader) {
        out.reg(A6XX_SP_PS_INSTR_SIZE(v.instruction_units));
        out.pkt7(CP_EVENT_WRITE7, {event_word(DEBUG_LABEL)});
    }

    out.pkt7(CP_SET_MARKER, {marker});
    for (auto reg : dispatch_dimensions(d))
        out.reg(reg);
    if (d.indirect.address) {
        // A8XX CP_EXEC_CS_INDIRECT reads its group counts on the CP without
        // waiting for an earlier WFI or cache event, so the ME wait sits right
        // before it: after the preamble, a CS barrier, and the driver-UBO
        // copies' trailing WFI alike (Turnip tu_cmd_buffer.cc:6301-6311,
        // draw_wfm 9402-9414; the draws' rule is DirectVfdPm4.cpp).
        out.pkt7(CP_WAIT_FOR_ME, {});
        out.pkt7(CP_EXEC_CS_INDIRECT, indirect_dispatch(d));
    } else {
        out.pkt7(CP_EXEC_CS, {0, CP_EXEC_CS_1_NGROUPS_X(d.groups[0]),
                             CP_EXEC_CS_2_NGROUPS_Y(d.groups[1]), CP_EXEC_CS_3_NGROUPS_Z(d.groups[2])});
    }

    if (long_shader)
        out.pkt7(CP_EVENT_WRITE7, {event_word(DEBUG_LABEL)});

    if (framing.last)
        end_batch_work(out, d.writeback, d.tag);
    return next;
}

bool validate_dispatch(std::span<const uint32_t> words, const Dispatch& d,
                       std::span<const uint32_t> argument_table, DispatchFraming framing,
                       const ComputeState& previous)
{
    if (!valid_layout(d) ||
        !std::ranges::equal(argument_table, pack_arguments(d)))
        return false;
    Reader in(words);
    if (framing.first) {
        if (!in.pkt7(CP_INDIRECT_BUFFER, {low(d.preamble.address), high(d.preamble.address),
                                         uint32_t(d.preamble.bytes / 4)}))
            return false;
    } else if (!framing.pipelined(d)) {
        const bool cp_read = framing.turnip && d.indirect.address;
        if (framing.turnip && !cp_read) {
            if (framing.dependency &&
                ((framing.image_write && !in.pkt7(CP_EVENT_WRITE7, {event_word(CACHE_CLEAN)})) ||
                 !in.pkt7(CP_WAIT_FOR_IDLE, {}) || !in.pkt7(CP_CCHE_INVALIDATE, {})))
                return false;
            if (!in.pkt7(CP_WAIT_FOR_IDLE, {}))
                return false;
        } else {
            if ((framing.dependency || cp_read) &&
                (!in.pkt7(CP_EVENT_WRITE7, {event_word(CACHE_CLEAN)}) ||
                 !in.pkt7(CP_EVENT_WRITE7, {event_word(CACHE_INVALIDATE7)})))
                return false;
            if (!in.pkt7(CP_WAIT_FOR_IDLE, {}) || (!d.indirect.address && !in.pkt7(CP_WAIT_FOR_ME, {})))
                return false;
        }
    }
    if (!framing.pipelined(d) && !in.reg(compute_mode()))
        return false;
    if (!in.reg(SP_UPDATE_CNTL(A8XX, .cs_state = true)))
        return false;
    const auto regs = shader_registers(d);
    for (size_t i = 0; i < regs.size(); ++i) {
        if (framing.pipelined(d) && previous.valid && regs[i].value == previous.values[i])
            continue;
        if (!in.reg(regs[i]))
            return false;
    }
    if (d.descriptors.address && !in.reg(bindless_root(tex::BindPoint::Compute, 0, d.descriptors.address)))
        return false;

    const auto& v = d.shader;
    if (v.isam_bindings &&
        !in.reg(bindless_root(tex::BindPoint::Compute, PIANO_DIRECT_STORAGE_SET, d.ibo_table.address)))
        return false;
    if ((d.descriptors.address || v.isam_bindings) && !in.reg(A6XX_SP_CS_BINDLESS_INVALIDATE(1)))
        return false;
    if (v.isam_bindings && !in.pkt7(CP_LOAD_STATE6_FRAG, ibo_payload(std::popcount(v.isam_bindings))))
        return false;
    if (v.constant_ubo >= 0 &&
        !in.pkt7(CP_LOAD_STATE6_FRAG, ubo_payload(v.constant_ubo, d.code.address +
                                                 v.constant_data_offset, v.constant_data_bytes)))
        return false;
    if (v.driver_ubo >= 0 && d.indirect.address) {
        for (unsigned axis = 0; axis < 3; ++axis)
            if (!in.pkt7(CP_MEM_TO_MEM, indirect_driver_copy(d, axis)))
                return false;
        if (!in.pkt7(CP_WAIT_MEM_WRITES, {}) ||
            !in.pkt7(CP_EVENT_WRITE7, {event_word(CACHE_INVALIDATE7)}) ||
            !in.pkt7(CP_WAIT_FOR_IDLE, {}))
            return false;
    }
    if ((v.driver_ubo >= 0 &&
         !in.pkt7(CP_LOAD_STATE6_FRAG, ubo_payload(v.driver_ubo, d.parameters.address,
                                                  v.driver_dwords * 4))) ||
        (v.argument_dwords &&
         !in.pkt7(CP_LOAD_STATE6_FRAG, ubo_payload(PIANO_DIRECT_ARGUMENT_UBO,
                                                  d.argument_table.address, v.argument_dwords * 4))) ||
        (v.air_data_dwords &&
         !in.pkt7(CP_LOAD_STATE6_FRAG, ubo_payload(PIANO_DIRECT_AIR_UBO,
                                                  d.air_data.address, v.air_data_dwords * 4))) ||
        (v.storage_dwords &&
         !in.pkt7(CP_LOAD_STATE6_FRAG, ubo_payload(PIANO_DIRECT_AIR_STORAGE_UBO,
                                                  d.storage.address, v.storage_dwords * 4))) ||
        (v.root_dwords &&
         !in.pkt7(CP_LOAD_STATE6_FRAG, ubo_payload(PIANO_DIRECT_AIR_ROOT_UBO,
                                                  d.root_table.address, v.root_dwords * 4))))
        return false;

    const bool long_shader = v.instruction_units > v.instruction_cache_units;
    if (long_shader &&
        (!in.reg(A6XX_SP_PS_INSTR_SIZE(v.instruction_units)) ||
         !in.pkt7(CP_EVENT_WRITE7, {event_word(DEBUG_LABEL)})))
        return false;
    if (!in.pkt7(CP_SET_MARKER, {marker}))
        return false;
    for (auto reg : dispatch_dimensions(d))
        if (!in.reg(reg))
            return false;

    const bool execute = d.indirect.address ? in.pkt7(CP_WAIT_FOR_ME, {}) &&
                                                  in.pkt7(CP_EXEC_CS_INDIRECT, indirect_dispatch(d))
                                            : in.pkt7(CP_EXEC_CS, {0, d.groups[0], d.groups[1], d.groups[2]});
    if (!execute ||
        (long_shader && !in.pkt7(CP_EVENT_WRITE7, {event_word(DEBUG_LABEL)})))
        return false;

    if (framing.last &&
        (!in.pkt7(CP_EVENT_WRITE7, {event_word(CACHE_FLUSH7)}) ||
         !in.pkt7(CP_EVENT_WRITE7, {cache_clean_timestamp, low(d.writeback.address),
                                   high(d.writeback.address), d.tag})))
        return false;
    return in.empty();
}

} // namespace piano::a830::detail
