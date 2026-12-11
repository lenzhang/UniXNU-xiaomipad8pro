// SPDX-License-Identifier: MIT
#include "DirectScanoutPlanner.hpp"

#include <cstring>

namespace piano::a830::present {
namespace {

// The threadgroups of `lanes` that cover `count` (the sum cannot wrap: neither word reaches 2^33).
constexpr uint64_t groups_for(uint64_t count, uint32_t lanes) { return (count + lanes - 1) / lanes; }

uint32_t load32(const std::byte* at) {
    uint32_t word = 0;
    std::memcpy(&word, at, sizeof word);
    return word;
}

void store32(std::byte* at, uint32_t word) { std::memcpy(at, &word, sizeof word); }

// A frame of `bytes_per_pixel` a pixel whose rows both spans hold: 4-byte pitches, every source row and every 4-byte scanout row
// inside its span.
bool frame_fits(std::span<const std::byte> source, std::span<std::byte> scanout, const FrameParams& p,
                uint64_t bytes_per_pixel) {
    if ((p.src_stride_bytes | p.dst_stride_bytes) & 3) return false;
    const uint64_t row = uint64_t(p.width) * 4;
    return rows_fit(source.size(), 0, p.src_stride_bytes, uint64_t(p.width) * bytes_per_pixel, p.height) &&
           rows_fit(scanout.size(), 0, p.dst_stride_bytes, row, p.height);
}

// Why a BGRA frame the common checks passed is not flipped (DpuFlip.h's direct path and checkSurface, NativeGopDisplay's
// bgraFetchFormat). Each false is one rule; the order is fixed, so a frame always names the same blocker.
FlipBlocker flip_blocker(const Surface& s, const FlipGate& gate, bool lossless) {
    if (!gate.dpu_reachable) return FlipBlocker::kDisabled;
    if (lossless && !gate.lossless_plane0_enabled) return FlipBlocker::kLosslessOff;
    if (!gate.fetch_is_opaque) return FlipBlocker::kAlpha;
    if (!gate.lease_acquired) return FlipBlocker::kLease;
    if (!gate.generation_verified) return FlipBlocker::kGeneration;
    if (s.bytes_per_row > kFlipMaxPitch || s.bytes_per_row % kFlipRowAlign) return FlipBlocker::kStride;
    if (s.offset % kFlipRowAlign) return FlipBlocker::kAlign;
    return FlipBlocker::kNone;
}

} // namespace

std::string_view action_name(Action action) {
    switch (action) {
        case Action::kDirectDpuFlip: return "DirectDpuFlip";
        case Action::kDirectGpuOpaqueBgra8: return "DirectGpuOpaqueBgra8";
        case Action::kDirectGpuConvertRgba16f: return "DirectGpuConvertRgba16f";
        case Action::kRefused: return "Refused";
    }
    return "Action?";
}

std::string_view refusal_name(Refusal refusal) {
    switch (refusal) {
        case Refusal::kNone: return "none";
        case Refusal::kUnknownFormat: return "unknown-format";
        case Refusal::kWideGamut64: return "wide-gamut-64";
        case Refusal::kPlaneCount: return "plane-count";
        case Refusal::kLayoutNotLinear: return "layout-not-linear";
        case Refusal::kZeroExtent: return "zero-extent";
        case Refusal::kPitchTooSmall: return "pitch-too-small";
        case Refusal::kPitchMisaligned: return "pitch-misaligned";
        case Refusal::kOffsetMisaligned: return "offset-misaligned";
        case Refusal::kPitchTooLarge: return "pitch-too-large";
        case Refusal::kRowsDoNotFit: return "rows-do-not-fit";
        case Refusal::kSizeMismatch: return "size-mismatch";
        case Refusal::kDispatchLimit: return "dispatch-limit";
        case Refusal::kThreadgroupShape: return "threadgroup-shape";
        case Refusal::kScanoutInvalid: return "scanout-invalid";
    }
    return "refusal?";
}

std::string_view flip_blocker_name(FlipBlocker blocker) {
    switch (blocker) {
        case FlipBlocker::kNone: return "none";
        case FlipBlocker::kDisabled: return "dpu-unreachable";
        case FlipBlocker::kLosslessOff: return "lossless-plane0-off";
        case FlipBlocker::kAlpha: return "flip-fetch-not-opaque";
        case FlipBlocker::kLease: return "lease";
        case FlipBlocker::kGeneration: return "generation";
        case FlipBlocker::kStride: return "flip-stride";
        case FlipBlocker::kAlign: return "flip-align";
    }
    return "blocker?";
}

void build_half_codes(bool encoded, std::span<uint32_t, 65536> out) {
    for (uint32_t bits = 0; bits < 65536; ++bits) out[bits] = native_half::code(uint16_t(bits), encoded);
}

bool reference_opaque_bgra8(std::span<const std::byte> source, std::span<std::byte> scanout, const FrameParams& params) {
    if (!params.height) return true;   // no row to store
    if (!frame_fits(source, scanout, params, 4)) return false;
    for (uint32_t y = 0; y < params.height; ++y) {
        const std::byte* from = source.data() + y * uint64_t(params.src_stride_bytes);
        std::byte* to = scanout.data() + y * uint64_t(params.dst_stride_bytes);
        for (uint32_t x = 0; x < params.width; ++x) store32(to + 4 * size_t(x), load32(from + 4 * size_t(x)) | 0xff000000u);
    }
    return true;
}

bool reference_rgba16f_to_bgrx8(std::span<const std::byte> source, std::span<std::byte> scanout,
                                std::span<const uint32_t> codes, const FrameParams& params) {
    if (!params.height) return true;   // no row to store
    if (codes.size() != 65536 || !frame_fits(source, scanout, params, 8)) return false;
    for (uint32_t y = 0; y < params.height; ++y) {
        const std::byte* from = source.data() + y * uint64_t(params.src_stride_bytes);
        std::byte* to = scanout.data() + y * uint64_t(params.dst_stride_bytes);
        for (uint32_t x = 0; x < params.width; ++x) {
            const uint32_t rg = load32(from + 8 * size_t(x)), ba = load32(from + 8 * size_t(x) + 4);
            const uint32_t pixel = (codes[rg & 0xffffu] << 16) | (codes[rg >> 16] << 8) | codes[ba & 0xffffu] | 0xff000000u;
            store32(to + 4 * size_t(x), pixel);
        }
    }
    return true;
}

Plan plan(const Surface& surface, const Scanout& scanout, const FlipGate& gate) {
    return plan(surface, scanout, gate, threadgroup_for(surface.width));
}

Plan plan(const Surface& s, const Scanout& o, const FlipGate& gate, Shape threads) {
    Plan out;
    const auto refuse = [&out](Refusal why) {
        out = Plan{};
        out.action = Action::kRefused;
        out.refusal = why;
        return out;
    };

    // The scanout: whole BGRX8 rows inside its extent (GpuScanoutPresenter.h validScanout, without the overflow), a pitch the
    // kernel's word carries.
    if (!o.width || !o.height || (o.stride_bytes & 3) || o.stride_bytes > UINT32_MAX ||
        !rows_fit(o.bytes, 0, o.stride_bytes, uint64_t(o.width) * 4, o.height))
        return refuse(Refusal::kScanoutInvalid);

    // One wave of 64 lanes (the pipeline's threadgroup is fixed when it is made).
    const uint64_t lanes = uint64_t(threads[0]) * threads[1] * threads[2];
    if (!threads[0] || !threads[1] || !threads[2] || lanes != 64) return refuse(Refusal::kThreadgroupShape);

    if (!s.width || !s.height) return refuse(Refusal::kZeroExtent);

    // The format: what a pixel is, and which frames are the DPU's own.
    uint32_t bytes_per_pixel = 0;
    bool half = false, lossless = false;
    switch (s.pixel_format) {
        case kFourccBgra8: bytes_per_pixel = 4; break;
        case kFourccBgra8Lossless: bytes_per_pixel = 4; lossless = true; break;
        case kFourccRgba16f: bytes_per_pixel = 8; half = true; break;
        // The wide-gamut 64-bit framebuffer: 8 bytes a pixel the display chain cannot show (every swap of it was refused).
        case kFourccWideGamut64: return refuse(Refusal::kWideGamut64);
        default: return refuse(Refusal::kUnknownFormat);
    }

    // Planes: these frames are one plane ('&BGA' and 'RGhA' exactly so; a 'BGRA' frame may declare none: DpuFlip.h takes at most
    // one), and nothing here repairs a top-level layout itself.
    if (s.pixel_format == kFourccBgra8 ? s.plane_count > 1 : s.plane_count != 1) return refuse(Refusal::kPlaneCount);

    // Layout: the kernels and the DPU read linear rows. An '&BGA' dictionary advertises lossless compression while plane 0
    // holds linear BGRA8: it is taken as linear once its rows fit (GopDirectScanout.h packedRgbLayout), as checked below.
    if (s.layout != Layout::kLinear && !(s.layout == Layout::kCompressed && lossless))
        return refuse(Refusal::kLayoutNotLinear);

    // Pitch and offset: a whole row of pixels in each pitch, both in whole words.
    const uint64_t row_bytes = uint64_t(s.width) * bytes_per_pixel;
    if (s.bytes_per_row < row_bytes) return refuse(Refusal::kPitchTooSmall);
    if (s.bytes_per_row & 3) return refuse(Refusal::kPitchMisaligned);
    if (s.offset & 3) return refuse(Refusal::kOffsetMisaligned);
    if (s.bytes_per_row > UINT32_MAX) return refuse(Refusal::kPitchTooLarge);

    // The rows the descriptor claims lie in the allocation: a division, never a product that could wrap.
    if (!rows_fit(s.alloc_size, s.offset, s.bytes_per_row, row_bytes, s.height)) return refuse(Refusal::kRowsDoNotFit);

    // A frame is the scanout's own size (the legacy presenter's rule; PianoDpu's direct flip asks the same).
    if (s.width != o.width || s.height != o.height) return refuse(Refusal::kSizeMismatch);

    // The grid: one thread a pixel, the edges by the kernel's own guards.
    const uint64_t groups_x = groups_for(s.width, threads[0]), groups_y = groups_for(s.height, threads[1]);
    if (groups_x > kMaxGroupsPerAxis || groups_y > kMaxGroupsPerAxis) return refuse(Refusal::kDispatchLimit);
    out.dispatch.threads = threads;
    out.dispatch.groups = {uint32_t(groups_x), uint32_t(groups_y), 1};
    out.dispatch.params = {s.width, s.height, uint32_t(s.bytes_per_row), uint32_t(o.stride_bytes)};

    // A half-float frame is converted (the display chain presents 8-bit BGRX scanout only); a BGRA frame is flipped or copied.
    if (half) {
        out.action = Action::kDirectGpuConvertRgba16f;
        out.half_encoded = s.half_encoded;
        return out;
    }
    out.flip_blocker = flip_blocker(s, gate, lossless);
    out.action = out.flip_blocker == FlipBlocker::kNone ? Action::kDirectDpuFlip : Action::kDirectGpuOpaqueBgra8;
    if (out.action == Action::kDirectDpuFlip) out.dispatch = Dispatch{};   // the DPU fetches the surface: nothing runs
    return out;
}

} // namespace piano::a830::present
