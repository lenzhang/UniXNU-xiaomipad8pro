// SPDX-License-Identifier: MIT
#pragma once

#include "../DirectLrz.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace piano::a830::tiler {

inline constexpr uint32_t gmem_bytes = 3u << 20;
inline constexpr uint32_t num_ccu = 6;
inline constexpr uint32_t tile_align_w = 96;
inline constexpr uint32_t tile_align_h = 32;
inline constexpr uint32_t max_extent = 1u << 14;
inline constexpr uint32_t num_vsc_pipes = 32;
inline constexpr uint32_t vsc_pad = 0x40;
inline constexpr uint32_t gmem_block_bytes = 8 * tile_align_w * tile_align_h;

struct Carve {
    uint32_t bytes, depth, color, pos, attr, bv_pos;
    std::array<uint32_t, 5> bytes_per_ccu; // depth, color, pos, attr, BV pos
};

// fd6_gmem_cache.h, A8XX branch (Mesa cecc0e96). Sysmem offsets are relative
// to the required scratch size, so they can be consumed without underflow.
constexpr Carve carve(bool sysmem = false)
{
    const std::array<uint32_t, 5> sizes{262144, sysmem ? 131072u : 16384u,
                                       sysmem ? 65536u : 24576u,
                                       sysmem ? 131072u : 49152u, 32768};
    const uint32_t bv_pos = (sysmem ? 3735552u : gmem_bytes) - num_ccu * sizes[4];
    const uint32_t attr = bv_pos - num_ccu * sizes[3];
    const uint32_t pos = attr - num_ccu * sizes[2];
    const uint32_t color = pos - num_ccu * sizes[1];
    return {bv_pos + num_ccu * sizes[4], color - num_ccu * sizes[0], color,
            pos, attr, bv_pos, sizes};
}

enum class Format : uint16_t { RGBA8, BGRA8, BGR10A2, RGBA16Float, RGBA32Float, Depth32Float, Stencil8, Depth16, Depth24Stencil8 };

// Keep the original plan IDs. Additional colors use a disjoint Metal range.
constexpr Format color_format(uint32_t metal) { return Format(0x400 + metal); }
constexpr uint32_t metal_color(Format format) { return uint32_t(format) - 0x400; }
enum class LoadAction : uint8_t { DontCare, Load, Clear };
enum class StoreAction : uint8_t { DontCare, Store, MultisampleResolve, StoreAndMultisampleResolve };

struct GpuRange {
    uint64_t iova = 0;
    uint64_t bytes = 0;
};

struct FlagSurface {
    GpuRange range;
    uint32_t row_pitch = 0;
    uint64_t layer_stride = 0;
};

struct Surface {
    // Uncompressed, same format as the attachment. Multisample backing
    // includes all samples. A resolve view is single-sample.
    GpuRange range;
    uint32_t row_pitch = 0;
    uint64_t layer_stride = 0; // zero for a single layer, or an explicit byte stride
    bool tiled = false;       // fdl6 TILE6_3, required for depth and stencil
    std::optional<FlagSurface> flags;
};

struct Attachment {
    Format format = Format::BGRA8;
    LoadAction load = LoadAction::DontCare;
    StoreAction store = StoreAction::DontCare;
    Surface backing;
    Surface resolve;
    // Native RB_RESOLVE_CLEAR_COLOR_DW0..3 in logical RGBA order before
    // COLOR_SWAP. For Depth32Float use the float bits, for Stencil8 use byte 0.
    std::array<uint32_t, 4> clear{};
    // Caller certifies that skipping an unchanged load/store pair on an
    // empty tile is safe with respect to staging and backing aliases.
    bool allow_empty_tile_skip = false;
    uint8_t clear_mask = 15;
};

struct Rect {
    uint32_t x = 0, y = 0, width = 0, height = 0;
};

enum class Binning : uint8_t { Automatic, Enabled, Disabled };

struct Pass {
    uint32_t width = 0, height = 0, layers = 1, samples = 1;
    std::array<std::optional<Attachment>, 8> colors;
    std::optional<Attachment> depth;
    std::optional<Attachment> stencil;
    std::optional<Rect> render_area; // absent means the entire framebuffer
    Binning binning = Binning::Automatic;
    uint32_t max_tile_width = 16416, max_tile_height = 16384;
    uint32_t tile_divisor = 1;
    bool force_sysmem = false;
    bool texture_feedback = false;
    bool dynamic_feedback = false;
    bool non_framebuffer_barrier = false;
    bool tessellation = false;
    bool transform_feedback = false;
    bool primitive_query = false;

    // Optional, stateless bandwidth choice. Framebuffer-local reads and
    // unbacked memoryless attachments keep GMEM when the pass can use it.
    bool tune_bandwidth = false;
    bool reads_own_attachments = false;
    bool sysmem_single_primitive = false;
    bool multisampled_render_to_single_sampled = false;
    bool latency_sensitive = false;
    uint32_t draw_count = 0;
    uint64_t draw_bytes = 0;
};

struct Plane {
    uint32_t offset = 0;         // Gen8 GMEM byte offset
    uint32_t bytes = 0;          // GMEM allocation, including inter-layer storage
    uint32_t bytes_per_pixel = 0; // all samples
    uint32_t layer_stride = 0;
};

struct Pipe {
    uint32_t x = 0, y = 0, width = 0, height = 0; // in tiles
};

struct VscLayout {
    uint32_t draw_pitch = 0, prim_pitch = 0, bytes = 0;
    uint32_t prim_offset = 0, draw_offset = 0, draw_size_offset = 0, visibility_offset = 0;
};

inline constexpr uint32_t initial_draw_pitch = 0x1000 + vsc_pad;
inline constexpr uint32_t initial_prim_pitch = 0x4000 + vsc_pad;
inline constexpr uint32_t vsc_overflow_flag = 1; // low bit of each reported pitch
inline constexpr uint32_t vsc_overflow_status_bytes = 2 * sizeof(uint32_t);
inline constexpr uint32_t vsc_overflow_bytes = vsc_overflow_status_bytes + num_vsc_pipes * sizeof(uint32_t);

// Mesa tu6_lazy_init_vsc. Streams are two arrays, followed by the draw-size
// and visibility tables. The overflow BO holds two tagged pitches followed
// by all-visible masks for rendering the current pass without bin data.
std::optional<VscLayout> vsc_layout(uint32_t draw_pitch = initial_draw_pitch,
                                    uint32_t prim_pitch = initial_prim_pitch);
std::optional<VscLayout> grow_vsc(const VscLayout& previous, uint32_t draw_overflow,
                                  uint32_t prim_overflow);

enum class Fallback : uint8_t {
    None, Empty, Requested, Feedback, Barrier, Tessellation, Capacity, Visibility,
    Transfer, Bandwidth
};

struct Plan {
    bool use_sysmem = false;
    Fallback fallback = Fallback::None;
    uint32_t tile_width = 0, tile_height = 0, tiles_x = 0, tiles_y = 0;
    uint32_t pipe_w = 0, pipe_h = 0, pipes_x = 0, pipes_y = 0;
    bool hw_binning = false;
    std::array<Pipe, num_vsc_pipes> pipes{};
    std::array<Plane, 10> planes{}; // MRT 0..7, depth, stencil
};

// Empty optional indicates an unrepresentable framebuffer or invalid attachment
// description. A valid pass requiring the caller's SYSMEM path has use_sysmem set.
std::optional<Plan> plan(const Pass& pass);

struct Resources {
    GpuRange binning_ib;
    GpuRange draw_ib;
    GpuRange vsc;
    GpuRange vsc_overflow; // two dwords: draw, prim. Initialize to zero for fresh feedback.
    uint32_t draw_pitch = initial_draw_pitch;
    uint32_t prim_pitch = initial_prim_pitch;
    GpuRange lrz;
};

enum class BuildError : uint8_t { None, InvalidPass, InvalidSurface, InvalidIb, InvalidVsc, Aliasing, CommandTooLarge };

struct CommandStream {
    Plan layout;
    BuildError error = BuildError::None;
    std::vector<uint32_t> words;
    size_t thread_select_words = 0;
    std::array<uint32_t, num_vsc_pipes> transfer_visibility_masks{};
    uint32_t conditional_transfers_per_tile = 0;
    uint64_t transfer_events = 0, transfer_bytes = 0;  // Encoded transfers and logical texel bytes.
    std::vector<lrz::Patch> lrz_patches;
};

// Emits an IB1 body for the initialized A830 graphics context. The caller owns
// ring framing, resource residency, submission and cache coherency with the CPU.
// IB2s supply pipeline/draw state and preserve the tile engine's pass registers,
// window, mode, visibility and threads. A pair of empty IBs describes a clear-only
// pass. With hardware binning, supply matching visibility and rendering variants.
// Scratch and overflow ranges must be private to the in-flight pass. On overflow,
// the caller must grow the streams before consuming results from a replay.
// The caller is responsible for replay safety if the draw IB has side effects.
CommandStream build(const Pass& pass, const Resources& resources);

} // namespace piano::a830::tiler
