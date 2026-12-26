// SPDX-License-Identifier: MIT
#pragma once

#include "../WordStream.hpp"
#include "../tiler/DirectGmemTiler.hpp"

#include <span>

namespace piano::a830::tex { struct FormatInfo; }

namespace piano::a830::sysmem {

inline constexpr uint32_t max_pm4_ib_words = 0xfffff;
inline constexpr uint32_t native_gmem_capacity = 12u << 20;

struct FlagSurface {
    tiler::GpuRange range; // Starts at the view's first UBWC flag layer.
    uint32_t row_pitch = 0; // Bytes.
    uint64_t layer_stride = 0; // Bytes. Zero derives the stride for a single layer.
};

struct Resources {
    tiler::GpuRange draw_ib;
    uint32_t gmem_capacity = native_gmem_capacity; // NativeAdrenoAbiDeviceInfo::gmem_bytes.
    std::array<std::optional<FlagSurface>, 8> color_flags;
    std::optional<FlagSurface> depth_flags;
    uint32_t max_ib_words = max_pm4_ib_words; // Optional IB1 budget, in dwords.
    bool elide_empty_pass = false; // The caller has ruled out non-raster effects.
    tiler::GpuRange lrz;
};

enum class BuildError : uint8_t {
    None,
    InvalidPass,
    InvalidSurface,
    InvalidIb,
    InsufficientGmem,
    Aliasing,
    UnsupportedResolve,
    UnsupportedEmptyDraw,
    CommandTooLarge,
};

// Where the parts of a pass are in the stream it was written to.
struct PassStream {
    BuildError error = BuildError::None;
    size_t head_sync_begin = 0, head_sync_end = 0;
    std::vector<lrz::Patch> lrz_patches;
};

// The words of 2D copies.
struct CommandStream {
    BuildError error = BuildError::None;
    std::vector<uint32_t> words;
};

// Emits the BR-only IB1 body for an initialized A830 graphics context. Route
// tiler::plan(pass)->use_sysmem here. The caller owns ring framing, mappings,
// residency, CPU synchronization, and draw IB contents. The draw IB supplies
// pipeline/draw state and preserves pass registers, the window, and CP state.
// With an LRZ allocation it also supplies matching LRZ controls per draw.
// It synchronizes shader feedback/barriers as needed.
//
// Attachment ranges start at the first layer of each view. Every attachment
// has backing in SYSMEM. Load and Store use it in place. DontCare makes the
// contents unspecified. Clear words use tiler::Attachment's native encoding.
// A multisample resolve runs after the draws on the 2D engine, from the
// backing into the single-sample resolve view (packed Z24S8 writes both
// aspects). UnsupportedResolve: multisampled-render-to-single-sampled.
// Empty render areas with an empty draw IB succeed without emitting words.
// An opaque draw IB can have non-raster side effects in such an area.
// The words are appended to `out`, offsets count from its start; after an error it is of no use. The attachment registers
// go to `attachments` too, when it is given.
PassStream build(const tiler::Pass& pass, const Resources& resources, a830::detail::WordStream& out,
                 a830::detail::StreamHooks hooks = {}, a830::detail::WordStream* attachments = nullptr);

// One 2D-engine (A2D) rectangle copy between non-overlapping allocations, without numeric
// conversion. A surface with UBWC flags needs its own format (tex::ubwc_transfer_format: the
// compressor depends on it). Any other surface may be copied through the unsigned format of its
// bytes per pixel (tex::copy_format), which moves the bits of every format, including a sample-
// interleaved MSAA block as one wide pixel (FDL stores those with cpp = bytes x samples).
struct ColorCopy {
    tiler::Surface source;
    tiler::Rect src;
    tiler::Surface destination;
    tiler::Rect dst;
    uint32_t source_width = 0, source_height = 0;
    const tex::FormatInfo* format = nullptr;
    // The source was written by an earlier copy of the same stream: clean and invalidate the
    // caches and wait for idle before reading it (tu_copy_image_to_image's staging step).
    bool after_previous = false;
};

// One BR-only stream for the copies in order: a single cache flush and wait on entry and on exit,
// so the stream is self-contained and may share a kernel job with the work around it. A copy into a
// UBWC block that an earlier one wrote runs after it, as after_previous asks for the source.
CommandStream copy_colors(std::span<const ColorCopy> copies, uint32_t gmem_capacity);

inline CommandStream copy_color(const tiler::Surface& source, tiler::Rect src,
                                const tiler::Surface& destination, tiler::Rect dst,
                                uint32_t source_width, uint32_t source_height,
                                const tex::FormatInfo& format, uint32_t gmem_capacity)
{
    const ColorCopy copy{source, src, destination, dst, source_width, source_height, &format};
    return copy_colors(std::span(&copy, 1), gmem_capacity);
}

// A rectangle of raw bytes between two non-overlapping linear allocations, at the same row and
// byte column in both: rows y .. y + height - 1, bytes x_bytes .. x_bytes + width_bytes - 1 of each
// row. The 2D engine copies it bit for bit (an integer format of the widest element that divides
// every address, pitch and length) and writes no byte outside it, unlike the tile engine's 16x4
// event window. A side whose base or pitch is not a multiple of 64 bytes is copied one row per
// blit from the 64-byte boundary below each row. Long copies take several IBs, in order.
struct LinearCopy {
    tiler::GpuRange source, destination; // Row 0, byte 0 of each side.
    uint32_t source_pitch = 0, destination_pitch = 0;
    uint32_t x_bytes = 0, y = 0, width_bytes = 0, height = 0;
};
std::vector<CommandStream> copy_linear(const LinearCopy& copy, uint32_t gmem_capacity);

} // namespace piano::a830::sysmem
