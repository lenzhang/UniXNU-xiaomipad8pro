// SPDX-License-Identifier: MIT
// The direct presenter's planner: what becomes of one frame (Phase 3b, WindowServer IOSurface zero-copy presentation). From the surface's
// descriptor and the scanout's it names one of four outcomes, never a guess:
//
//   DirectDpuFlip            the DPU fetches the surface itself: no copy at all (a 'BGRA' frame, or an '&BGA' one that holds rows)
//   DirectGpuOpaqueBgra8     direct_scanout_opaque_bgra8 copies the frame to the scanout with alpha 0xff
//   DirectGpuConvertRgba16f  direct_scanout_rgba16f_to_bgrx8 converts a half-float frame through the display driver's table
//   Refused                  a reason code: '&w4a' (8 bytes a pixel: every swap of it was refused, int-089), a frame whose rows do not
//                            fit what it claims, a pitch under its width, planes it should not have, ...
//
// Every rule here is the display chain's own (NativeGopDisplay's surface rules, PianoDpu's DpuFlip.h checkSurface, the legacy presenter's
// frame checks in GpuScanoutPresenter.h), and all of the arithmetic is overflow-free: a product is never taken before its operands are
// bounded, and a frame's rows are proved to fit by a division (rows_fit), not by comparing an offset that could wrap.
// Pure C++20: no Metal, no IOKit. The reference functions are what the two kernels store, for the CPU to verify the GPU against.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "DirectHalfCodes.h"

namespace piano::a830::present {

// The frame formats, as IOSurface and the display driver spell their tags (GopCompose.h, GopShot.h).
inline constexpr uint32_t kFourccBgra8 = 0x42475241u;          // 'BGRA': 8 bits a channel, blue first
inline constexpr uint32_t kFourccBgra8Lossless = 0x26424741u;  // '&BGA': lossless-compression dictionary, tiles or rows of BGRA8
inline constexpr uint32_t kFourccRgba16f = 0x52476841u;        // 'RGhA': IEEE-754 binary16, red in the low half
inline constexpr uint32_t kFourccWideGamut64 = 0x26773461u;    // '&w4a': the wide-gamut 64-bit framebuffer, 8 bytes a pixel

enum class Layout : uint32_t { kLinear = 0, kCompressed, kTiled, kUnknown };

struct Surface {
    uint32_t pixel_format = 0;
    uint32_t width = 0, height = 0;   // plane 0, pixels and rows
    uint64_t offset = 0;              // plane 0's first byte, from the allocation's start
    uint64_t bytes_per_row = 0;       // plane 0's pitch
    uint64_t alloc_size = 0;          // the whole allocation
    uint32_t plane_count = 0;
    Layout layout = Layout::kLinear;  // what the producer says of it (an '&BGA' frame in tiles is kCompressed, in rows kLinear)
    bool half_encoded = false;        // 'RGhA' only: values already sRGB-encoded (boot-arg fb-half=2); else linear light
};

struct Scanout {                     // the panel mode the presenter serves
    uint32_t width = 0, height = 0;
    uint64_t stride_bytes = 0;
    uint64_t bytes = 0;              // the scanout mapping's whole extent
};

// What the direct flip needs beyond the surface: each false leaves the frame to the GPU copy and names the blocker in the plan.
struct FlipGate {
    bool dpu_reachable = false;           // PianoDpu's flip service was found (NativeGopDisplay::findFlipService)
    bool lossless_plane0_enabled = false; // native-gop-display-flip-lossless=1: an '&BGA' frame is offered as 'BGRA' from plane 0
    bool fetch_is_opaque = false;         // the flip clears SRC_FORMAT bit 8 (per-pixel alpha) for a shown surface, as the copy forces 0xff
    bool lease_acquired = false;          // adrenodisplay::BackingLease effective under canAcquire(now, target)
    bool generation_verified = false;     // GetSurfaceGen (method 20) is the generation the GPU wrote
};

enum class Action : uint32_t { kDirectDpuFlip = 0, kDirectGpuOpaqueBgra8, kDirectGpuConvertRgba16f, kRefused };

// Why a frame is refused. Values are stable (0 is never a refusal): the wire can carry the number.
enum class Refusal : uint32_t {
    kNone = 0,
    kUnknownFormat = 1,     // not one of the four tags
    kWideGamut64 = 2,       // '&w4a'
    kPlaneCount = 3,        // more planes than the format is shown through ('&BGA' and 'RGhA' only as one plane)
    kLayoutNotLinear = 4,   // tiled, unknown, or compressed without the '&BGA' plane-0 rule
    kZeroExtent = 5,        // a width or a height of 0
    kPitchTooSmall = 6,     // bytes_per_row under width * bytes a pixel
    kPitchMisaligned = 7,   // a pitch that is not a multiple of 4 bytes
    kOffsetMisaligned = 8,  // plane 0's offset that is not a multiple of 4 bytes
    kPitchTooLarge = 9,     // a pitch over 32 bits: the kernel's word cannot carry it
    kRowsDoNotFit = 10,     // the rows run past the allocation (the overflow case)
    kSizeMismatch = 11,     // the frame is not the scanout's size
    kDispatchLimit = 12,    // more threadgroups in x or y than a dispatch carries (65535)
    kThreadgroupShape = 13, // not one wave of 64 lanes
    kScanoutInvalid = 14,   // the scanout's own words do not describe rows that fit
};

// Why a BGRA frame was not flipped. Diagnostic only: the frame is copied, the reason tells which gate to look at.
enum class FlipBlocker : uint32_t {
    kNone = 0,
    kDisabled = 1,       // no DPU flip service, or flips are off
    kLosslessOff = 2,    // '&BGA' with native-gop-display-flip-lossless=0
    kAlpha = 3,          // the flip would blend the frame's own alpha instead of showing it opaque
    kLease = 4,          // the display lease is not this presenter's
    kGeneration = 5,     // the surface's generation is not the one the GPU wrote
    kStride = 6,         // a pitch over 65535 bytes or not a multiple of 64
    kAlign = 7,          // plane 0's offset is not a multiple of 64
};

// The kernel's uniform words (buffer(3)): DirectScanoutParams of DirectScanoutKernels.metal, the legacy kernels' `constant uint4 &p`
// with the pitches in bytes.
struct FrameParams {
    uint32_t width, height, src_stride_bytes, dst_stride_bytes;
    constexpr bool operator==(const FrameParams&) const = default;
};
static_assert(sizeof(FrameParams) == 16, "the kernel reads four words");

struct Dispatch {
    std::array<uint32_t, 3> threads{1, 1, 1};   // the pipeline's fixed threadgroup
    std::array<uint32_t, 3> groups{0, 0, 0};    // threadgroups in the grid
    FrameParams params{};                       // buffer(3)
};

struct Plan {
    Action action = Action::kRefused;
    Refusal refusal = Refusal::kNone;           // set when action is kRefused, else kNone
    FlipBlocker flip_blocker = FlipBlocker::kNone;   // set when a BGRA frame is copied instead of flipped
    bool half_encoded = false;                  // the table a conversion reads (the surface's word)
    Dispatch dispatch{};                        // set for the two GPU outcomes, else zero (a flipped frame runs nothing)
};

using Shape = std::array<uint32_t, 3>;
inline constexpr Shape kWave64Row{64, 1, 1};    // 64 lanes: 256 consecutive bytes of one row
inline constexpr Shape kWave64Tile{16, 4, 1};   // narrow rows: fewer idle lanes at the right edge
inline constexpr uint64_t kMaxGroupsPerAxis = 65535;
inline constexpr uint64_t kFlipRowAlign = 64;   // PianoDpu's policy (DpuFlip.h kRowAlign): rows and offsets
inline constexpr uint64_t kFlipMaxPitch = 0xffff;

std::string_view action_name(Action action);
std::string_view refusal_name(Refusal refusal);
std::string_view flip_blocker_name(FlipBlocker blocker);

// The threadgroup for a frame of this width: one wave of 64 lanes, a row of 64 pixels, or a 16 x 4 tile when the row is narrower.
constexpr Shape threadgroup_for(uint32_t width) { return width >= kWave64Row[0] ? kWave64Row : kWave64Tile; }

// offset + (height - 1) * stride + row_bytes <= length, proved without an overflow (GopCompose.h surfaceRowsFit).
constexpr bool rows_fit(uint64_t length, uint64_t offset, uint64_t stride, uint64_t row_bytes, uint64_t height) {
    if (!height || stride < row_bytes || offset > length || row_bytes > length - offset) return false;
    return height == 1 || stride <= (length - offset - row_bytes) / (height - 1);
}

// The plan for one frame. A refused frame carries its reason and no dispatch; a flipped one no dispatch either (nothing runs).
Plan plan(const Surface& surface, const Scanout& scanout, const FlipGate& gate);
Plan plan(const Surface& surface, const Scanout& scanout, const FlipGate& gate, Shape threads);

// ---- the CPU reference: exactly what the kernels store ------------------------------------------------------------------
// The 8-bit code of every 16-bit half pattern as the kernel's table: 65536 words, one per pattern (the display driver's table).
void build_half_codes(bool encoded, std::span<uint32_t, 65536> out);

// direct_scanout_opaque_bgra8 on the CPU: each row's pixels with alpha 0xff, every other byte of the scanout left alone.
// False (and nothing written) when the frame or the scanout does not hold the rows the words describe.
bool reference_opaque_bgra8(std::span<const std::byte> source, std::span<std::byte> scanout, const FrameParams& params);

// direct_scanout_rgba16f_to_bgrx8 on the CPU, through a table of build_half_codes.
bool reference_rgba16f_to_bgrx8(std::span<const std::byte> source, std::span<std::byte> scanout,
                                std::span<const uint32_t> codes, const FrameParams& params);

} // namespace piano::a830::present
