// SPDX-License-Identifier: MIT
// Host verification of the direct presenter: the planner's admissions and refusals, the half codes against exact arithmetic and the
// display driver's own header, and the compiled DirectScanoutKernels.metallib on this Mac's GPU against the CPU reference, byte for
// byte: the panel's 3048 x 2032 frame at its 12288-byte pitch, odd sizes, pitches that differ on the two sides or are not multiples of
// 8, transparent alpha, and each of the 65536 half patterns in every channel and both tables.
// Built as Objective-C++ from this .cpp (test_present.sh: clang++ -x objective-c++). Exit 0: every check held, 1: one did not, 2: no run.
//   direct-scanout-tests LIBRARY.metallib [--quick] [--planner-only]
//     --quick         the panel-size frames are left out (the mutation checks of test_present.sh)
//     --planner-only   the planner and the half codes only: no Metal device is opened
#import <Metal/Metal.h>
#include "DirectScanoutPlanner.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#ifdef DIRECT_PRESENT_HALF_CODES_HEADER
// The display driver's header itself (found by test_present.sh), for the comparison of every code. Its namespace is nested: this build
// carries the copy in DirectScanoutPlanner.hpp.
namespace canonical {
#include DIRECT_PRESENT_HALF_CODES_HEADER
}
#endif

using piano::a830::present::Action;
using piano::a830::present::FlipBlocker;
using piano::a830::present::FlipGate;
using piano::a830::present::FrameParams;
using piano::a830::present::Layout;
using piano::a830::present::Plan;
using piano::a830::present::Refusal;
using piano::a830::present::Scanout;
using piano::a830::present::Shape;
using piano::a830::present::Surface;
namespace present = piano::a830::present;

namespace {

uint64_t g_checks = 0, g_failures = 0;

bool check(bool held, const std::string& what) {
    ++g_checks;
    if (!held) {
        if (g_failures <= 40) std::printf("FAIL %s\n", what.c_str());
        ++g_failures;
    }
    return held;
}

constexpr uint32_t kW = 3048, kH = 2032;   // the panel
constexpr uint64_t kPitch = 12288;         // its scanout pitch: 3048 * 4 = 12192 bytes of pixels, padded to a multiple of 64
constexpr uint64_t kPanelBytes = kPitch * kH;

Scanout panel_scanout() { return Scanout{kW, kH, kPitch, kPanelBytes}; }

Surface bgra_frame() {
    Surface s;
    s.pixel_format = present::kFourccBgra8;
    s.width = kW;
    s.height = kH;
    s.bytes_per_row = kPitch;
    s.alloc_size = kPanelBytes;
    s.plane_count = 1;
    return s;
}

FlipGate flips_on() { return FlipGate{true, true, true, true, true}; }
FlipGate flips_off() { return FlipGate{}; }

bool flipped(const Plan& p) {
    return p.action == Action::kDirectDpuFlip && p.refusal == Refusal::kNone && p.flip_blocker == FlipBlocker::kNone &&
           p.dispatch.groups == Shape{0, 0, 0};
}

bool copied(const Plan& p, FlipBlocker blocker) {
    return p.action == Action::kDirectGpuOpaqueBgra8 && p.refusal == Refusal::kNone && p.flip_blocker == blocker &&
           p.dispatch.groups != Shape{0, 0, 0} && p.dispatch.threads != Shape{1, 1, 1};
}

bool refused(const Plan& p, Refusal why) {
    return p.action == Action::kRefused && p.refusal == why && p.flip_blocker == FlipBlocker::kNone &&
           p.dispatch.groups == Shape{0, 0, 0} && p.dispatch.threads == Shape{1, 1, 1} && !p.half_encoded;
}

bool same_plan(const Plan& a, const Plan& b) {
    return a.action == b.action && a.refusal == b.refusal && a.flip_blocker == b.flip_blocker &&
           a.half_encoded == b.half_encoded && a.dispatch.threads == b.dispatch.threads &&
           a.dispatch.groups == b.dispatch.groups && a.dispatch.params == b.dispatch.params;
}

// ---- the planner -------------------------------------------------------------------------------------------------------------

void test_rows_fit() {
    // (height - 1) * stride + row_bytes + offset <= length, at the boundary and past it, and never by an overflowing sum.
    check(!present::rows_fit(100, 0, 40, 32, 3) && present::rows_fit(112, 0, 40, 32, 3) && !present::rows_fit(111, 0, 40, 32, 3),
          "rows_fit: the last row's end is the boundary [rows-fit]");
    check(present::rows_fit(124, 12, 40, 32, 3) && !present::rows_fit(123, 12, 40, 32, 3), "rows_fit: the offset counts [rows-fit]");
    check(!present::rows_fit(112, 0, 31, 32, 3) && !present::rows_fit(112, 0, 40, 32, 0) && !present::rows_fit(112, 113, 40, 32, 3) &&
              !present::rows_fit(112, 100, 40, 32, 3),
          "rows_fit: a pitch under a row, no rows, an offset past the end, a row that does not fit [rows-fit]");
    check(present::rows_fit(32, 0, 32, 32, 1) && !present::rows_fit(31, 0, 32, 32, 1),
          "rows_fit: one row needs only its bytes [rows-fit]");
    check(present::rows_fit(UINT64_MAX, 0, UINT32_MAX, 1ull << 31, 3), "rows_fit: three rows of a 4 GiB pitch fit in 2^64 bytes [rows-fit]");
    // Against exact 128-bit arithmetic on random words, most of them near their limits.
    std::mt19937_64 rng(0x5eed);
    const auto near = [&rng](uint64_t top) {   // a word in [0, top], biased towards the top, where the sums grow
        uint64_t v = rng();
        switch (rng() % 4) {
            case 0: v %= 4097; break;                              // small
            case 1: if (top > 4096) v = top - v % 4097; break;     // just under the top
            case 2: v >>= rng() % 64; break;                       // any magnitude
            default: break;                                        // the whole range
        }
        return top == UINT64_MAX ? v : v % (top + 1);
    };
    bool same = true;
    for (uint32_t i = 0; i < 200000 && same; ++i) {
        const uint64_t length = near(UINT64_MAX), offset = near(length), stride = near(UINT64_MAX), row = near(UINT64_MAX),
                         height = near(1ull << 40);
        const unsigned __int128 end = (unsigned __int128)(height ? height - 1 : 0) * stride + row + offset;
        const bool exact = height && stride >= row && end <= length;
        if (present::rows_fit(length, offset, stride, row, height) != exact) same = false;
    }
    check(same, "rows_fit: 200000 random frames agree with 128-bit arithmetic [rows-fit]");
}

void test_planner() {
    const Scanout panel = panel_scanout();
    const Surface frame = bgra_frame();

    // ---- admissions: a BGRA frame is flipped, or copied on an exact grid
    check(flipped(present::plan(frame, panel, flips_on())), "'BGRA' panel frame: DirectDpuFlip with every gate on [admit]");
    check(flipped(present::plan(frame, panel, flips_on(), present::kWave64Tile)), "the threadgroup does not change a flip [admit]");
    FlipGate gate = flips_on();
    gate.fetch_is_opaque = false;
    check(copied(present::plan(frame, panel, gate), FlipBlocker::kAlpha),
          "a flip whose fetch keeps per-pixel alpha is not taken: the frame is copied with 0xff [flip-alpha]");
    gate = flips_on();
    gate.lease_acquired = false;
    check(copied(present::plan(frame, panel, gate), FlipBlocker::kLease), "no display lease: copied [flip-lease]");
    gate = flips_on();
    gate.generation_verified = false;
    check(copied(present::plan(frame, panel, gate), FlipBlocker::kGeneration), "the surface's generation is not the GPU's: copied [flip-generation]");
    gate = flips_on();
    gate.dpu_reachable = false;
    check(copied(present::plan(frame, panel, gate), FlipBlocker::kDisabled), "no DPU flip service: copied [flip-disabled]");
    gate = flips_on();
    gate.lossless_plane0_enabled = false;
    check(flipped(present::plan(frame, panel, gate)), "'BGRA' flips without the lossless switch: it is '&BGA''s [admit]");

    // ---- the exact grid: 3048 pixels are 48 waves of 64, 2032 rows one wave each
    const Plan copy = present::plan(frame, panel, flips_off());
    check(copy.dispatch.threads == Shape{64, 1, 1} && copy.dispatch.groups == Shape{48, 2032, 1} &&
              copy.dispatch.params == FrameParams{kW, kH, 12288, 12288},
          "copied panel frame: 64x1x1, 48 x 2032 x 1 groups, words 3048 2032 12288 12288 [grid]");
    check(present::threadgroup_for(64) == Shape{64, 1, 1} && present::threadgroup_for(3048) == Shape{64, 1, 1} &&
              present::threadgroup_for(63) == Shape{16, 4, 1} && present::threadgroup_for(0) == Shape{16, 4, 1},
          "a row of 64 pixels or more takes 64x1x1, a narrower one 16x4x1 [grid]");
    const Plan tiled = present::plan(frame, panel, flips_off(), present::kWave64Tile);
    check(tiled.dispatch.threads == Shape{16, 4, 1} && tiled.dispatch.groups == Shape{191, 508, 1} &&
              tiled.dispatch.params == copy.dispatch.params,
          "the same frame on 16x4x1: 191 x 508 x 1 groups, the same words [grid]");

    // ---- '&BGA' in rows; its tiles belong to the DPU's decoder and to no kernel here
    Surface bga = frame;
    bga.pixel_format = present::kFourccBgra8Lossless;
    bga.layout = Layout::kCompressed;
    check(refused(present::plan(bga, panel, flips_on()), Refusal::kLayoutNotLinear), "'&BGA' tiles are never read as rows [layout]");
    bga.layout = Layout::kLinear;
    gate = flips_on();
    gate.lossless_plane0_enabled = false;
    check(copied(present::plan(bga, panel, gate), FlipBlocker::kLosslessOff),
          "'&BGA' with the lossless switch off: copied, never flipped [flip-lossless]");
    check(flipped(present::plan(bga, panel, flips_on())), "'&BGA' in rows: DirectDpuFlip with the lossless switch on [admit]");
    bga.plane_count = 2;
    check(refused(present::plan(bga, panel, flips_on()), Refusal::kPlaneCount), "'&BGA' with two planes: refused [planes]");
    bga.plane_count = 0;
    check(refused(present::plan(bga, panel, flips_on()), Refusal::kPlaneCount), "'&BGA' with no plane count: refused [planes]");

    // ---- 'RGhA': converted, never flipped
    Surface half = frame;
    half.pixel_format = present::kFourccRgba16f;
    half.bytes_per_row = kW * 8;
    half.alloc_size = kW * 8 * kH;
    Plan plan = present::plan(half, panel, flips_on());
    check(plan.action == Action::kDirectGpuConvertRgba16f && plan.refusal == Refusal::kNone && !plan.half_encoded &&
              plan.flip_blocker == FlipBlocker::kNone && plan.dispatch.groups == Shape{48, 2032, 1} &&
              plan.dispatch.params == FrameParams{kW, kH, 24384, 12288},
          "'RGhA' panel frame: DirectGpuConvertRgba16f at 24384 bytes a row, linear light, even with every gate on [admit]");
    half.half_encoded = true;
    plan = present::plan(half, panel, flips_off());
    check(plan.action == Action::kDirectGpuConvertRgba16f && plan.half_encoded,
          "'RGhA' with values already sRGB-encoded (fb-half=2): converted with the encoded table [admit]");
    half.bytes_per_row = kW * 8 - 4;
    check(refused(present::plan(half, panel, flips_off()), Refusal::kPitchTooSmall), "'RGhA' pitch under width * 8: refused [pitch-small]");
    half.bytes_per_row = kW * 8;
    half.plane_count = 0;
    check(refused(present::plan(half, panel, flips_off()), Refusal::kPlaneCount), "'RGhA' with no plane count: refused [planes]");
    half.plane_count = 1;
    half.layout = Layout::kCompressed;
    check(refused(present::plan(half, panel, flips_off()), Refusal::kLayoutNotLinear), "a compressed 'RGhA': refused [layout]");
}

void test_planner_refusals() {
    const Scanout panel = panel_scanout();
    const Surface frame = bgra_frame();
    Surface s = frame;

    // ---- '&w4a': the wide-gamut 64-bit framebuffer, whatever its geometry and the gates
    s.pixel_format = present::kFourccWideGamut64;
    s.bytes_per_row = kW * 8;
    s.alloc_size = kW * 8 * kH;
    for (const FlipGate gates : {flips_off(), flips_on()})
        check(refused(present::plan(s, panel, gates), Refusal::kWideGamut64), "'&w4a' (8 bytes a pixel): refused [wide-gamut]");
    // ---- a tag this planner does not know ('b3a8' is the extended-range 10-bit format, 'ARGB' a byte order)
    for (const uint32_t tag : {0u, 0x62336138u, 0x41524742u, 0xffffffffu}) {
        s = frame;
        s.pixel_format = tag;
        check(refused(present::plan(s, panel, flips_off()), Refusal::kUnknownFormat), "an unknown tag: refused [format]");
    }

    // ---- the extent
    s = frame;
    s.width = 0;
    check(refused(present::plan(s, panel, flips_off()), Refusal::kZeroExtent), "no width: refused [extent]");
    s = frame;
    s.height = 0;
    check(refused(present::plan(s, panel, flips_off()), Refusal::kZeroExtent), "no height: refused [extent]");

    // ---- the pitch and plane 0's offset
    s = frame;
    s.bytes_per_row = kW * 4 - 4;
    check(refused(present::plan(s, panel, flips_off()), Refusal::kPitchTooSmall), "a pitch under width * 4: refused [pitch-small]");
    s.bytes_per_row = kW * 4;
    check(copied(present::plan(s, panel, flips_on()), FlipBlocker::kStride),
          "a tight pitch is a whole row for the copy, not for the flip (rows in multiples of 64) [flip-pitch]");
    s = frame;
    s.bytes_per_row = kW * 4 + 1;
    check(refused(present::plan(s, panel, flips_off()), Refusal::kPitchMisaligned), "a pitch that is not a multiple of 4: refused [pitch-4]");
    s = frame;
    s.offset = 2;
    check(refused(present::plan(s, panel, flips_off()), Refusal::kOffsetMisaligned), "plane 0 at offset 2: refused [offset]");
    s = frame;
    s.bytes_per_row = 1ull << 32;
    s.alloc_size = (1ull << 32) * kH;
    check(refused(present::plan(s, panel, flips_off()), Refusal::kPitchTooLarge), "a pitch over 32 bits: refused [pitch-wide]");

    // ---- rows that do not fit what the frame claims (the overflow case)
    s = frame;
    s.alloc_size = kW * 4 + kPitch * (kH - 1) - 4;
    check(refused(present::plan(s, panel, flips_off()), Refusal::kRowsDoNotFit), "four bytes short of the last row: refused [rows]");
    s.alloc_size = 0;
    check(refused(present::plan(s, panel, flips_off()), Refusal::kRowsDoNotFit), "no allocation: refused [rows]");
    s = frame;
    s.offset = kPanelBytes + 4096;
    check(refused(present::plan(s, panel, flips_off()), Refusal::kRowsDoNotFit), "plane 0 past the allocation: refused [rows]");
    s = frame;
    s.width = 1u << 29;
    s.height = 3;
    s.bytes_per_row = 0xfffffffcu;
    s.alloc_size = 1ull << 32;
    check(refused(present::plan(s, panel, flips_off()), Refusal::kRowsDoNotFit),
          "three rows of a 4 GiB pitch in a 4 GiB allocation: refused by the division, no sum wraps [rows]");

    // ---- a frame that is not the scanout's size
    s = frame;
    s.width = 1003;
    s.height = 517;
    s.bytes_per_row = 4096;
    s.alloc_size = 4096 * 517;
    check(refused(present::plan(s, panel, flips_off()), Refusal::kSizeMismatch), "a 1003 x 517 frame for a 3048 x 2032 scanout: refused [size]");

    // ---- planes: one, or none for 'BGRA'
    s = frame;
    s.plane_count = 2;
    check(refused(present::plan(s, panel, flips_on()), Refusal::kPlaneCount), "'BGRA' with two planes: refused [planes]");
    s.plane_count = 0;
    check(flipped(present::plan(s, panel, flips_on())), "'BGRA' with no plane count: taken as one [planes]");

    // ---- layout: only linear rows
    for (const Layout layout : {Layout::kTiled, Layout::kUnknown, Layout::kCompressed}) {
        s = frame;
        s.layout = layout;
        check(refused(present::plan(s, panel, flips_on()), Refusal::kLayoutNotLinear),
              "a tiled, unknown or compressed 'BGRA' frame: refused [layout]");
    }

    // ---- the scanout's own words
    for (const Scanout bad : {Scanout{0, kH, kPitch, kPanelBytes}, Scanout{kW, 0, kPitch, kPanelBytes},
                              Scanout{kW, kH, kW * 4 - 4, kPanelBytes}, Scanout{kW, kH, kW * 4 + 1, kPanelBytes},
                              Scanout{kW, kH, kPitch, kPanelBytes - 4096}, Scanout{kW, kH, 1ull << 32, 1ull << 40}})
        check(refused(present::plan(frame, bad, flips_on()), Refusal::kScanoutInvalid),
              "a scanout that does not hold whole 4-byte rows: refused [scanout]");

    // ---- the threadgroup: one wave of 64 lanes, whatever its shape
    for (const Shape shape : {Shape{128, 1, 1}, Shape{0, 64, 1}, Shape{64, 0, 1}, Shape{1, 1, 0}, Shape{64, 4, 1}, Shape{1, 1, 1}})
        check(refused(present::plan(frame, panel, flips_off(), shape), Refusal::kThreadgroupShape),
              "a threadgroup that is not 64 lanes: refused [shape]");
    const Plan lanes32 = present::plan(frame, panel, flips_off(), Shape{32, 2, 1});
    check(lanes32.dispatch.threads == Shape{32, 2, 1} && lanes32.dispatch.groups == Shape{96, 1016, 1},
          "32x2x1 is 64 lanes too: 96 x 1016 x 1 groups [shape]");

    // ---- the grid's limits: 65535 threadgroups on an axis
    const Scanout tall{kW, 65536, kPitch, kPitch * 65536};
    Surface high = frame;
    high.height = 65536;
    high.alloc_size = kPitch * 65536;
    check(refused(present::plan(high, tall, flips_off()), Refusal::kDispatchLimit), "65536 rows on 64x1x1: one group too many [limit]");
    const Plan split = present::plan(high, tall, flips_off(), Shape{32, 2, 1});
    check(split.dispatch.groups == Shape{96, 32768, 1}, "the same rows on 32x2x1 fit: 96 x 32768 x 1 groups [limit]");
    const Scanout very_wide{1048577, 4, 4194312, 4194312ull * 4};
    Surface long_row = bgra_frame();
    long_row.width = 1048577;
    long_row.height = 4;
    long_row.bytes_per_row = 4194312;
    long_row.alloc_size = 4194312ull * 4;
    check(refused(present::plan(long_row, very_wide, flips_off(), Shape{16, 4, 1}), Refusal::kDispatchLimit),
          "1048577 pixels on 16x4x1: one group too many [limit]");

    // ---- the flip's own pitch rules: rows and offsets in multiples of 64 bytes, a pitch of at most 65535 bytes
    s = bgra_frame();
    s.bytes_per_row = kPitch + 4;
    s.alloc_size = (kPitch + 4) * kH;
    check(copied(present::plan(s, panel, flips_on()), FlipBlocker::kStride), "a pitch that is not a multiple of 64: copied [flip-pitch]");
    s = bgra_frame();
    s.offset = 32;
    check(copied(present::plan(s, panel, flips_on()), FlipBlocker::kAlign), "plane 0 at offset 32: copied [flip-align]");
    const Scanout small{64, 16, 4096, 4096 * 16};
    Surface big = bgra_frame();
    big.width = 64;
    big.height = 16;
    big.bytes_per_row = 65600;
    big.alloc_size = 65600 * 16;
    check(copied(present::plan(big, small, flips_on()), FlipBlocker::kStride),
          "a pitch of 65600 bytes is over the flip's 65535: copied [flip-pitch]");
    big.bytes_per_row = 65472;
    big.alloc_size = 65472 * 16;
    check(flipped(present::plan(big, small, flips_on())), "a pitch of 65472 bytes (1023 * 64): flipped [flip-pitch]");

    // ---- one frame, one plan: the first gate that fails is the blocker named, whatever else fails
    FlipGate gate = flips_on();
    gate.dpu_reachable = false;
    gate.fetch_is_opaque = false;
    check(copied(present::plan(s, panel, gate), FlipBlocker::kDisabled), "no DPU and a blending fetch: 'dpu-unreachable' is named [order]");
    gate = flips_on();
    gate.lossless_plane0_enabled = false;
    gate.lease_acquired = false;
    Surface bga = bgra_frame();
    bga.pixel_format = present::kFourccBgra8Lossless;
    check(copied(present::plan(bga, panel, gate), FlipBlocker::kLosslessOff),
          "'&BGA', the switch off and no lease: 'lossless-plane0-off' is named [order]");
}

void test_planner_invariants() {
    const Scanout panel = panel_scanout();
    Surface half = bgra_frame();
    half.pixel_format = present::kFourccRgba16f;
    half.bytes_per_row = kW * 8;
    half.alloc_size = kW * 8 * kH;
    Surface bga = bgra_frame();
    bga.pixel_format = present::kFourccBgra8Lossless;
    bga.layout = Layout::kCompressed;
    const std::vector<Surface> probes{bgra_frame(), bga, half, Surface{}, Surface{present::kFourccWideGamut64, 16, 16, 0, 128, 2048, 1}};
    bool stable = true, shaped = true;
    for (const Surface& probe : probes)
        for (const FlipGate& gates : {flips_off(), flips_on()}) {
            const Plan a = present::plan(probe, panel, gates), b = present::plan(probe, panel, gates);
            stable = stable && same_plan(a, b);
            shaped = shaped && ((a.action == Action::kRefused) == (a.refusal != Refusal::kNone));
            if (a.action == Action::kRefused) {
                shaped = shaped && a.dispatch.groups == Shape{0, 0, 0};
            } else if (a.action == Action::kDirectDpuFlip) {
                shaped = shaped && a.dispatch.groups == Shape{0, 0, 0};
            } else {
                // A GPU outcome: 64 lanes, whole groups that cover the frame and no more than one lane's width past it, the words of the frame.
                const Shape& t = a.dispatch.threads;
                const Shape& g = a.dispatch.groups;
                shaped = shaped && uint64_t(t[0]) * t[1] * t[2] == 64 && g[2] == 1 && g[0] && g[1] &&
                         uint64_t(g[0]) * t[0] >= probe.width && uint64_t(g[0] - 1) * t[0] < probe.width &&
                         uint64_t(g[1]) * t[1] >= probe.height && uint64_t(g[1] - 1) * t[1] < probe.height &&
                         a.dispatch.params ==
                             FrameParams{probe.width, probe.height, uint32_t(probe.bytes_per_row), uint32_t(panel.stride_bytes)} &&
                         (a.action != Action::kDirectGpuConvertRgba16f || a.half_encoded == probe.half_encoded);
            }
        }
    check(stable, "the same frame and gates plan to the same words every time [deterministic]");
    check(shaped, "every plan is shaped by its outcome: a reason or a grid, 64 lanes, whole groups over the frame [invariant]");

    // ---- every code is named, and no two codes of a kind share a name
    bool named = true;
    size_t count = 0;
    const auto unique = [&](std::vector<std::string_view>& kind, std::string_view name) {
        named = named && !name.empty() && name.back() != '?' && std::find(kind.begin(), kind.end(), name) == kind.end();
        kind.push_back(name);
        ++count;
    };
    std::vector<std::string_view> refusals, actions, blockers;
    for (Refusal r = Refusal::kNone; r <= Refusal::kScanoutInvalid; r = Refusal(uint32_t(r) + 1)) unique(refusals, present::refusal_name(r));
    for (Action a = Action::kDirectDpuFlip; a <= Action::kRefused; a = Action(uint32_t(a) + 1)) unique(actions, present::action_name(a));
    for (FlipBlocker b = FlipBlocker::kNone; b <= FlipBlocker::kAlign; b = FlipBlocker(uint32_t(b) + 1))
        unique(blockers, present::flip_blocker_name(b));
    check(named && count == 15 + 4 + 8, "every action, refusal and blocker has a name of its own [names]");
    check(present::refusal_name(Refusal(99)) == "refusal?" && present::action_name(Action(99)) == "Action?" &&
              present::flip_blocker_name(FlipBlocker(99)) == "blocker?",
          "a code without a name says so [names]");
}

// ---- the half codes -----------------------------------------------------------------------------------------------------------

double half_value(uint32_t bits) {
    const uint32_t sign = bits >> 15, exponent = (bits >> 10) & 31, mantissa = bits & 1023;
    const double magnitude = exponent ? std::ldexp(double(1024 + mantissa), int(exponent) - 25) : std::ldexp(double(mantissa), -24);
    return sign ? -magnitude : magnitude;
}

// What the display driver's tables say, derived a second time for the comparison: the encoded table is round-half-up(255 * h) exactly, in
// whole numbers (255 * h is a whole number of 2^-k for a half h); the linear table is round-half-up(255 * sRGB(h)) with the transfer of
// IEC 61966-2-1 (12.92 * h to 0.0031308, then 1.055 * h^(1/2.4) - 0.055), at most 255.
uint32_t derived_code(uint32_t bits, bool encoded) {
    const uint32_t sign = bits >> 15, exponent = (bits >> 10) & 31, mantissa = bits & 1023;
    if (sign || bits > 0x7c00) return 0;   // every negative (so -0.0) and every NaN
    if (bits == 0x7c00) return 255;        // +infinity
    uint32_t code;
    if (encoded) {
        const uint64_t numerator = uint64_t(exponent ? 1024 + mantissa : mantissa) * 255;
        const int shift = exponent ? 25 - int(exponent) : 24;
        code = uint32_t(shift <= 0 ? numerator << -shift : (numerator + (1ull << shift) / 2) >> shift);
    } else {
        const double h = half_value(bits);
        const double srgb = h <= 0.0031308 ? 12.92 * h : 1.055 * std::pow(h, 1.0 / 2.4) - 0.055;
        code = uint32_t(std::floor(255.0 * srgb + 0.5));
    }
    return code > 255 ? 255 : code;
}

using Codes = std::array<uint32_t, 65536>;

void test_half_codes(const Codes& linear, const Codes& encoded) {
    bool derived = true, properties = true, monotonic = true, same_as_header = true;
    for (uint32_t bits = 0; bits < 65536; ++bits) {
        const uint32_t l = linear[bits], e = encoded[bits];
        derived = derived && l == derived_code(bits, false) && e == derived_code(bits, true);
        properties = properties && l <= 255 && e <= 255;
        const uint32_t sign = bits >> 15;
        if (sign || (!sign && bits > 0x7c00)) properties = properties && l == 0 && e == 0;   // negatives and NaNs
        if (bits == 0x7c00) properties = properties && l == 255 && e == 255;                // +infinity
        if (bits < 0x7bff) monotonic = monotonic && linear[bits + 1] >= l && encoded[bits + 1] >= e;
#ifdef DIRECT_PRESENT_HALF_CODES_HEADER
        same_as_header = same_as_header && canonical::native_half::code(uint16_t(bits), false) == l &&
                         canonical::native_half::code(uint16_t(bits), true) == e;
#else
        (void)same_as_header;
#endif
    }
    check(derived, "all 65536 half patterns, both tables: the codes are the derived round-to-nearest codes [half-codes]");
    check(properties, "all 65536 half patterns: negatives, -0.0, NaNs and -inf are 0, +inf is 255, no code over 255 [half-codes]");
    check(monotonic, "both tables never fall as the pattern rises [half-codes]");
#ifdef DIRECT_PRESENT_HALF_CODES_HEADER
    check(same_as_header, "all 65536 half patterns, both tables: the codes are the display driver header's own [half-codes-header]");
#else
    std::printf("note: built without DIRECT_PRESENT_HALF_CODES_HEADER: the display driver's header was not compared\n");
#endif
    // The named patterns.
    const struct { uint32_t bits, linear, encoded; const char* what; } named[] = {
        {0x0000, 0, 0, "+0.0"},                       {0x8000, 0, 0, "-0.0"},
        {0x0001, 0, 0, "the smallest subnormal"},     {0x03ff, 0, 0, "the largest subnormal"},
        {0x0400, 0, 0, "the smallest normal"},        {0x3555, 156, 85, "a third"},
        {0x3800, 188, 128, "0.5 (the encoded tie rounds up)"}, {0x3bff, 255, 255, "the half under 1.0"},
        {0x3c00, 255, 255, "1.0"},                    {0x7bff, 255, 255, "the largest finite half"},
        {0x7c00, 255, 255, "+inf"},                   {0xfc00, 0, 0, "-inf"},
        {0x7c01, 0, 0, "the smallest NaN"},           {0x7e00, 0, 0, "a quiet NaN"},
        {0xfe00, 0, 0, "a negative quiet NaN"},       {0xffff, 0, 0, "the last pattern, a negative NaN"},
        {0x08f9, 0, 0, "the pattern under the linear threshold of 1"}, {0x08fa, 1, 0, "the linear threshold of 1"},
        {0x1804, 6, 0, "the pattern under the encoded threshold of 1"}, {0x1805, 6, 1, "the encoded threshold of 1"},
    };
    bool codes = true;
    for (const auto& n : named) codes = codes && linear[n.bits] == n.linear && encoded[n.bits] == n.encoded;
    check(codes, "the named patterns have the table's codes (NaN 0, -0.0 0, > 1.0 255, the thresholds round to nearest) [half-codes]");
}

// ---- frames on the CPU: the mappings, the canary, the hash ------------------------------------------------------------------

constexpr uint64_t kPage = 4096;
constexpr uint64_t page_rounded(uint64_t bytes) { return (bytes + kPage - 1) & ~(kPage - 1); }

// A frame's mapping: its rows page-rounded, then four rows more. A kernel that wrote past its last row would land in that guard (a
// mismatch), never outside the buffer (a GPU fault).
constexpr uint64_t mapped_bytes(uint64_t pitch, uint32_t height) { return page_rounded(pitch * height) + page_rounded(4 * pitch); }

// A scanout before the kernel runs: a pattern that depends on a byte's place, so a write one row or one pixel off shows.
std::byte canary(size_t at) { return std::byte(uint32_t(at) * 0x9e3779b1u >> 24 ^ uint32_t(at >> 8)); }

// FNV-1a over 8-byte words, as the frontend hashes its sources.
uint64_t hash_bytes(const std::byte* data, size_t bytes) {
    uint64_t hash = 1469598103934665603ull;
    for (size_t at = 0; at < bytes; at += 8) {
        uint64_t word = 0;
        std::memcpy(&word, data + at, std::min(size_t(8), bytes - at));
        hash = (hash ^ word) * 1099511628211ull;
    }
    return hash;
}

// ---- the CPU reference --------------------------------------------------------------------------------------------------------

void test_reference() {
    // A 3 x 2 BGRA frame in 20-byte rows, the transparent pixel of the failure the alpha rule exists for, the padding left alone.
    const uint32_t frame[10] = {0x00112233u, 0xfedcba98u, 0x7f654321u, 0xdeadbeefu, 0xdeadbeefu, 0x00000000u, 0xffffffffu, 0x01020304u,
                                0xdeadbeefu, 0xdeadbeefu};
    std::vector<std::byte> source(20 * 2), scanout(20 * 2 + 32), expected;
    std::memcpy(source.data(), frame, sizeof frame);
    for (size_t at = 0; at < scanout.size(); ++at) scanout[at] = canary(at);
    expected = scanout;
    for (uint32_t i = 0; i < 6; ++i) {
        const uint32_t v = frame[(i / 3) * 5 + i % 3] | 0xff000000u;
        std::memcpy(expected.data() + (i / 3) * 20 + (i % 3) * 4, &v, 4);
    }
    const FrameParams p{3, 2, 20, 20};
    check(present::reference_opaque_bgra8(source, scanout, p), "the reference copies a frame that fits [reference]");
    check(scanout == expected, "the reference writes the 6 pixels and nothing else [reference][padding]");
    uint32_t pixel = 0;
    std::memcpy(&pixel, scanout.data(), 4);
    check(pixel == 0xff112233u, "the reference stores 0x00112233 as 0xff112233 [reference][alpha]");
    std::memcpy(&pixel, scanout.data() + 20, 4);
    check(pixel == 0xff000000u, "the reference stores a black transparent pixel opaque [reference][alpha]");

    // Two pixels of halves: (a third, 0.5, 1.0) and (a NaN, -0.0, +inf), the alpha halves 0 and the last pattern (a negative NaN).
    const uint16_t halves[8] = {0x3555, 0x3800, 0x3c00, 0x0000, 0x7e00, 0x8000, 0x7c00, 0xffff};
    source.assign(24 * 1, std::byte{0});
    scanout.assign(24 + 16, std::byte{0});
    std::memcpy(source.data(), halves, sizeof halves);
    Codes linear, encoded;
    present::build_half_codes(false, linear);
    present::build_half_codes(true, encoded);
    const Codes* const tables[2] = {&linear, &encoded};
    const uint32_t wanted[2] = {0xff9cbcffu, 0xff5580ffu};   // linear: 156, 188, 255; encoded: 85, 128, 255
    for (int e = 0; e < 2; ++e) {
        std::memset(scanout.data(), 0, scanout.size());
        check(present::reference_rgba16f_to_bgrx8(source, scanout, *tables[e], FrameParams{2, 1, 24, 24}),
              "the reference converts a frame that fits [reference]");
        std::memcpy(&pixel, scanout.data(), 4);
        check(pixel == wanted[e], "the reference converts (a third, 0.5, 1.0) through the table [reference][channels]");
        std::memcpy(&pixel, scanout.data() + 4, 4);
        check(pixel == 0xff0000ffu, "a NaN, -0.0 and +inf are 0, 0, 255, whatever the alpha half was [reference][channels]");
    }
    // A frame the words do not cover is refused, and nothing is written.
    std::memset(scanout.data(), 0, scanout.size());
    check(!present::reference_opaque_bgra8(source, scanout, FrameParams{4, 2, 20, 20}) &&
              !present::reference_rgba16f_to_bgrx8(source, scanout, linear, FrameParams{4, 1, 24, 24}),
          "a frame whose rows the spans do not hold is refused by the reference [reference]");
    size_t touched = 0;
    for (const std::byte b : scanout) touched += b != std::byte{0};
    check(touched == 0, "a refused frame writes nothing [reference]");
}

// Where a written scanout differs from its reference: the pixels of the frame, and the bytes that are not a frame pixel's (the padding
// after each row, the rows past the last one). `first` is the first differing byte when `any`.
struct Difference {
    uint64_t pixels = 0, padding = 0;
    size_t first = 0;
    bool any = false;
};

Difference compare_scanout(const std::byte* written, const std::byte* reference, uint64_t pitch, uint32_t width, uint32_t height,
                          size_t bytes) {
    Difference d;
    const uint64_t row = uint64_t(width) * 4;
    const auto padding = [&](uint64_t from, uint64_t to) {
        for (uint64_t at = from; at < to; ++at)
            if (written[at] != reference[at]) {
                ++d.padding;
                if (!d.any || at < d.first) d.first = size_t(at);
                d.any = true;
            }
    };
    for (uint32_t y = 0; y < height; ++y) {
        const uint64_t base = uint64_t(y) * pitch;
        for (uint32_t x = 0; x < width; ++x) {
            uint32_t a = 0, b = 0;
            std::memcpy(&a, written + base + 4 * uint64_t(x), 4);
            std::memcpy(&b, reference + base + 4 * uint64_t(x), 4);
            if (a != b) {
                ++d.pixels;
                if (!d.any || base + 4 * uint64_t(x) < d.first) d.first = size_t(base + 4 * uint64_t(x));
                d.any = true;
            }
        }
        padding(base + row, base + pitch);
    }
    padding(uint64_t(height) * pitch, bytes);
    return d;
}

// The comparison is not vacuous: one wrong pixel, one byte of padding and one byte past the last row are each told apart and placed.
void test_comparator() {
    // A 4 x 3 frame in 24-byte rows: pixels at 0..15 of a row, padding at 16..23, and a fourth row past the frame.
    std::vector<std::byte> reference(24 * 4);
    for (size_t at = 0; at < reference.size(); ++at) reference[at] = std::byte(at * 7);
    const auto compare = [&](const std::vector<std::byte>& written) {
        return compare_scanout(written.data(), reference.data(), 24, 4, 3, reference.size());
    };
    Difference d = compare(reference);
    check(!d.any && d.pixels == 0 && d.padding == 0, "a scanout equal to its reference: no difference [comparator]");
    std::vector<std::byte> written = reference;
    written[24 + 8 + 1] = std::byte{0};   // a byte of the third pixel of the second row
    d = compare(written);
    check(d.any && d.pixels == 1 && d.padding == 0 && d.first == 32, "one wrong pixel is one pixel, placed at its first byte [comparator]");
    written = reference;
    written[24 + 17] = std::byte{0};      // the padding of the second row
    d = compare(written);
    check(d.any && d.pixels == 0 && d.padding == 1 && d.first == 41, "one byte of padding is padding, placed [comparator]");
    written = reference;
    written[24 * 3 + 5] = std::byte{0};   // a row past the last one
    d = compare(written);
    check(d.any && d.pixels == 0 && d.padding == 1 && d.first == 77, "a byte past the last row is padding [comparator]");
    written = reference;
    written[4] = std::byte{0};            // the second pixel of the first row (28 there)
    written[95] = std::byte{0};           // and the last byte past the frame (153 there)
    d = compare(written);
    check(d.pixels == 1 && d.padding == 1 && d.first == 4, "two differences are counted where each lies [comparator]");
}

// ---- the GPU ------------------------------------------------------------------------------------------------------------------

struct Gpu {
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLComputePipelineState> opaque = nil, half = nil;
    id<MTLBuffer> codes[2] = {nil, nil};   // buffer(2) of the conversion: the linear table, the encoded table
    Codes tables[2] = {};                  // the same words on the CPU, for the reference
};

// A frame to run: its size, the pitch on each side, and the pipeline's threadgroup.
struct FrameCase {
    const char* name;
    uint32_t width, height;
    uint64_t src_pitch, dst_pitch;
    Shape shape;
};

enum class Fill : uint8_t { kRandom, kAlphaSweep, kAllPatterns };

// The BGRA pixels. Random bytes: the alpha of nearly every pixel is not 0xff. Or one pixel of every alpha, with 0x00112233 at (3, 5):
// the transparent pixel of the failure the alpha rule exists for.
void fill_bgra(std::vector<std::byte>& source, const FrameCase& c, Fill fill, std::mt19937_64& rng) {
    for (uint32_t y = 0; y < c.height; ++y)
        for (uint32_t x = 0; x < c.width; ++x) {
            uint32_t pixel = uint32_t(rng());
            if (fill == Fill::kAlphaSweep) {
                pixel = ((x & 0xffu) << 24) | ((0x51a3u + y * 2654435761u + x * 40503u) & 0xffffffu);
                if (x == 3 && y == 5) pixel = 0x00112233u;
            }
            std::memcpy(source.data() + uint64_t(y) * c.src_pitch + 4 * uint64_t(x), &pixel, 4);
        }
}

// The halves. Random, by class: any pattern, just under 1.0, around 0.5 (where the encoded table has its tie), subnormals, around 1.0,
// the linear table's knee, any non-negative, any negative. Or every pattern once, placed so that three rotations bring each pattern to
// each channel (odd multipliers permute the patterns).
void fill_half(std::vector<std::byte>& source, const FrameCase& c, Fill fill, std::mt19937_64& rng, uint32_t rotation) {
    for (uint32_t y = 0; y < c.height; ++y)
        for (uint32_t x = 0; x < c.width; ++x) {
            uint32_t rg, ba;
            if (fill == Fill::kAllPatterns) {
                const uint32_t pattern = y * c.width + x, a = pattern * 40503u, b = pattern * 42403u;
                const uint32_t red[3] = {pattern, b & 0xffffu, a & 0xffffu}, green[3] = {a & 0xffffu, pattern, b & 0xffffu},
                             blue[3] = {b & 0xffffu, a & 0xffffu, pattern};
                rg = red[rotation] | green[rotation] << 16;
                ba = blue[rotation] | (pattern ^ 0x8000u) << 16;   // the alpha half: the pattern with its sign bit
            } else {
                uint16_t halves[4];
                for (uint16_t& h : halves) {
                    switch (rng() % 8) {
                        case 0: h = uint16_t(rng()); break;                              // any pattern
                        case 1: h = uint16_t(0x3c00 - rng() % 0x400); break;              // just under 1.0
                        case 2: h = uint16_t(0x3800 + rng() % 0x80); break;               // around 0.5
                        case 3: h = uint16_t(rng() % 0x400); break;                       // subnormals
                        case 4: h = uint16_t(0x3bff + rng() % 0x20); break;               // around 1.0 and past it
                        case 5: h = uint16_t(0x0800 + rng() % 0x100); break;              // the linear knee
                        case 6: h = uint16_t(rng() % 0x8000); break;                      // any non-negative
                        default: h = uint16_t(0x8000 | rng() % 0x8000); break;            // any negative
                    }
                }
                rg = halves[0] | uint32_t(halves[1]) << 16;
                ba = halves[2] | uint32_t(halves[3]) << 16;
            }
            std::memcpy(source.data() + uint64_t(y) * c.src_pitch + 8 * uint64_t(x), &rg, 4);
            std::memcpy(source.data() + uint64_t(y) * c.src_pitch + 8 * uint64_t(x) + 4, &ba, 4);
        }
}

// Fills a frame, plans it, runs the kernel on the plan's own grid, and holds the scanout against the CPU reference: every pixel, the
// padding after each row and the guard rows past the last one, the alpha of every pixel as the GPU stored it, and the source, which
// nothing may write.
bool run_frame(Gpu& gpu, const FrameCase& c, bool half, bool encoded, Fill fill, uint32_t rotation, std::mt19937_64& rng) {
    Surface s;
    s.pixel_format = half ? present::kFourccRgba16f : present::kFourccBgra8;
    s.width = c.width;
    s.height = c.height;
    s.bytes_per_row = c.src_pitch;
    s.alloc_size = mapped_bytes(c.src_pitch, c.height);
    s.plane_count = 1;
    s.half_encoded = encoded;
    const Scanout mode{c.width, c.height, c.dst_pitch, mapped_bytes(c.dst_pitch, c.height)};
    const Plan plan = present::plan(s, mode, flips_off(), c.shape);
    const std::string what = std::string(c.name) + (half ? (encoded ? " [encoded]" : " [linear]") : "");
    if (plan.action != (half ? Action::kDirectGpuConvertRgba16f : Action::kDirectGpuOpaqueBgra8))
        return check(false, what + ": the planner did not take the frame [admit]");

    std::vector<std::byte> source(size_t(s.alloc_size)), scanout(size_t(mode.bytes)), expected(size_t(mode.bytes));
    for (size_t at = 0; at < scanout.size(); ++at) scanout[at] = canary(at);
    if (half)
        fill_half(source, c, fill, rng, rotation);
    else
        fill_bgra(source, c, fill, rng);
    const uint64_t source_hash = hash_bytes(source.data(), source.size());
    expected = scanout;
    const FrameParams params = plan.dispatch.params;
    const bool referenced = half ? present::reference_rgba16f_to_bgrx8(source, expected, gpu.tables[encoded], params)
                                 : present::reference_opaque_bgra8(source, expected, params);
    if (!referenced) return check(false, what + ": the CPU reference refused the frame [reference]");

    id<MTLBuffer> source_buffer = [gpu.device newBufferWithBytes:source.data() length:source.size() options:MTLResourceStorageModeShared];
    id<MTLBuffer> scanout_buffer = [gpu.device newBufferWithBytes:scanout.data() length:scanout.size() options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> commands = source_buffer && scanout_buffer ? [gpu.queue commandBuffer] : nil;
    id<MTLComputeCommandEncoder> encoder = commands ? [commands computeCommandEncoder] : nil;
    if (!encoder) return check(false, what + ": no buffer or encoder [gpu]");
    [encoder setComputePipelineState:half ? gpu.half : gpu.opaque];
    [encoder setBuffer:source_buffer offset:0 atIndex:0];
    [encoder setBuffer:scanout_buffer offset:0 atIndex:1];
    if (half) [encoder setBuffer:gpu.codes[encoded] offset:0 atIndex:2];
    [encoder setBytes:&params length:sizeof params atIndex:3];
    [encoder dispatchThreadgroups:MTLSizeMake(plan.dispatch.groups[0], plan.dispatch.groups[1], plan.dispatch.groups[2])
           threadsPerThreadgroup:MTLSizeMake(plan.dispatch.threads[0], plan.dispatch.threads[1], plan.dispatch.threads[2])];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) return check(false, what + ": the command buffer did not complete [gpu]");
    std::printf("  %s: %.3f ms on the GPU, %u x %u x %u groups of %u x %u x %u\n", what.c_str(),
                double(commands.GPUEndTime - commands.GPUStartTime) * 1000.0, plan.dispatch.groups[0], plan.dispatch.groups[1],
                plan.dispatch.groups[2], plan.dispatch.threads[0], plan.dispatch.threads[1], plan.dispatch.threads[2]);

    const std::byte* written = static_cast<const std::byte*>(scanout_buffer.contents);
    const Difference d = compare_scanout(written, expected.data(), c.dst_pitch, c.width, c.height, scanout.size());
    if (d.any) {
        const uint64_t at = d.first;
        std::printf("  %s: first at byte %llu (row %llu, column %llu)\n", what.c_str(), (unsigned long long)at,
                    (unsigned long long)(at / c.dst_pitch), (unsigned long long)(at % c.dst_pitch));
    }
    check(d.pixels == 0, what + ": every pixel is the reference's [pixels]");
    check(d.padding == 0, what + ": the padding and the rows past the last one are untouched [padding]");

    // The alpha rule, read from the GPU's own bytes: every pixel opaque, whatever the frame's alpha was. And the transparent pixel.
    uint64_t translucent = 0;
    for (uint32_t y = 0; y < c.height; ++y)
        for (uint32_t x = 0; x < c.width; ++x) translucent += written[uint64_t(y) * c.dst_pitch + 4 * uint64_t(x) + 3] != std::byte{0xff};
    check(translucent == 0, what + ": the GPU stored alpha 0xff in every pixel [alpha]");
    if (fill == Fill::kAlphaSweep) {
        uint32_t pixel = 0;
        std::memcpy(&pixel, written + 5 * c.dst_pitch + 3 * 4, 4);
        check(pixel == 0xff112233u, what + ": 0x00112233 is 0xff112233 on the GPU [alpha]");
    }
    // The source is what it was.
    const bool source_whole = std::memcmp(source_buffer.contents, source.data(), source.size()) == 0 &&
                              hash_bytes(static_cast<const std::byte*>(source_buffer.contents), source.size()) == source_hash;
    check(source_whole, what + ": the source is not written [source]");
    return d.pixels == 0 && d.padding == 0 && translucent == 0 && source_whole;
}

void test_gpu(const char* library_path, const Codes& linear, const Codes& encoded, bool quick) {
    Gpu gpu;
    gpu.tables[0] = linear;
    gpu.tables[1] = encoded;
    gpu.device = MTLCreateSystemDefaultDevice();
    if (!gpu.device) {
        check(false, "no Metal device on this Mac [gpu]");
        return;
    }
    std::printf("device: %s\n", gpu.device.name.UTF8String);
    NSError* error = nil;
    id<MTLLibrary> library = [gpu.device newLibraryWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:library_path]]
                                                      error:&error];
    if (!library) {
        std::printf("  %s\n", error.localizedDescription.UTF8String);
        check(false, "the metallib loads [library]");
        return;
    }
    std::vector<std::string> names;
    for (NSString* name in library.functionNames) names.emplace_back(name.UTF8String);
    std::sort(names.begin(), names.end());
    check(names == std::vector<std::string>({"direct_scanout_opaque_bgra8", "direct_scanout_rgba16f_to_bgrx8"}),
          "the library holds the two kernels and nothing else [library]");
    id<MTLFunction> opaque_function = [library newFunctionWithName:@"direct_scanout_opaque_bgra8"];
    id<MTLFunction> half_function = [library newFunctionWithName:@"direct_scanout_rgba16f_to_bgrx8"];
    gpu.opaque = opaque_function ? [gpu.device newComputePipelineStateWithFunction:opaque_function error:&error] : nil;
    gpu.half = half_function ? [gpu.device newComputePipelineStateWithFunction:half_function error:&error] : nil;
    if (!gpu.opaque || !gpu.half) std::printf("  %s\n", error.localizedDescription.UTF8String);
    check(gpu.opaque && gpu.half, "both kernels make compute pipelines [library]");
    if (!gpu.opaque || !gpu.half) return;
    check(gpu.opaque.maxTotalThreadsPerThreadgroup >= 64 && gpu.half.maxTotalThreadsPerThreadgroup >= 64,
          "64 lanes fit a threadgroup [library]");
    std::printf("pipelines: opaque %lu threads a threadgroup at most, %lu a SIMD group; conversion %lu, %lu\n",
                (unsigned long)gpu.opaque.maxTotalThreadsPerThreadgroup, (unsigned long)gpu.opaque.threadExecutionWidth,
                (unsigned long)gpu.half.maxTotalThreadsPerThreadgroup, (unsigned long)gpu.half.threadExecutionWidth);
    gpu.queue = [gpu.device newCommandQueue];
    for (int e = 0; e < 2; ++e)
        gpu.codes[e] = [gpu.device newBufferWithBytes:gpu.tables[e].data() length:65536 * sizeof(uint32_t)
                                               options:MTLResourceStorageModeShared];
    if (!gpu.queue || !gpu.codes[0] || !gpu.codes[1]) {
        check(false, "a command queue and the two code tables [gpu]");
        return;
    }

    std::mt19937_64 rng(0xd17ec7);
    const Shape row = present::kWave64Row, tile = present::kWave64Tile, square{8, 8, 1};
    struct Case {
        const char* name;
        uint32_t width, height;
        uint64_t src, dst;
        Shape shape;
        Fill fill;
    };
    // --quick (the mutation checks) leaves out the panel-size frames.
    const auto panel_size = [](const Case& c) { return uint64_t(c.width) * c.height > 1000000; };
    const Case bgra_cases[] = {
        {"panel 3048x2032, 12288-byte rows on both sides", kW, kH, 12288, 12288, row, Fill::kRandom},
        {"panel, source rows 12352 bytes", kW, kH, 12352, 12288, row, Fill::kRandom},
        {"panel, scanout rows 12800 bytes", kW, kH, 12288, 12800, row, Fill::kRandom},
        {"panel on 16x4x1", kW, kH, 12288, 12288, tile, Fill::kRandom},
        {"panel on 8x8x1", kW, kH, 12288, 12288, square, Fill::kRandom},
        {"odd 1003x517, rows 4072 and 4048 bytes", 1003, 517, 4072, 4048, row, Fill::kRandom},
        {"odd 1003x517 on 16x4x1", 1003, 517, 4072, 4048, tile, Fill::kRandom},
        {"odd 1003x517 on 8x8x1", 1003, 517, 4072, 4048, square, Fill::kRandom},
        {"odd 1003x517, tight rows of 4012 bytes", 1003, 517, 4012, 4012, row, Fill::kRandom},
        {"every alpha, 520x130, rows 2140 and 2116 bytes", 520, 130, 2140, 2116, row, Fill::kAlphaSweep},
        {"every alpha, 520x130, on 16x4x1", 520, 130, 2140, 2116, tile, Fill::kAlphaSweep},
        {"1x1", 1, 1, 4, 4, tile, Fill::kRandom},
        {"1x1 in padded rows", 1, 1, 64, 68, row, Fill::kRandom},
        {"1x9", 1, 9, 4, 8, tile, Fill::kRandom},
        {"9x1", 9, 1, 40, 36, tile, Fill::kRandom},
        {"3x3 on 16x4x1", 3, 3, 16, 12, tile, Fill::kRandom},
        {"63x7", 63, 7, 252, 256, tile, Fill::kRandom},
        {"64x1", 64, 1, 256, 260, row, Fill::kRandom},
        {"65x3", 65, 3, 260, 264, row, Fill::kRandom},
        {"127x129 on 8x8x1", 127, 129, 508, 512, square, Fill::kRandom},
    };
    const Case half_cases[] = {
        {"panel 3048x2032, rows 24384 and 12288 bytes", kW, kH, 24384, 12288, row, Fill::kRandom},
        {"panel, source rows 24448 bytes", kW, kH, 24448, 12288, row, Fill::kRandom},
        {"panel on 16x4x1", kW, kH, 24384, 12288, tile, Fill::kRandom},
        {"odd 1003x517, rows 8036 and 4048 bytes", 1003, 517, 8036, 4048, row, Fill::kRandom},
        {"odd 1003x517 on 8x8x1", 1003, 517, 8036, 4048, square, Fill::kRandom},
        {"odd 1003x517, tight rows of 8024 bytes", 1003, 517, 8024, 4012, row, Fill::kRandom},
        {"1x1 in padded rows", 1, 1, 68, 64, tile, Fill::kRandom},
        {"7x5", 7, 5, 60, 28, tile, Fill::kRandom},
    };
    std::printf("BGRA frames (direct_scanout_opaque_bgra8), against the CPU reference:\n");
    for (const Case& c : bgra_cases) {
        if (quick && panel_size(c)) continue;
        run_frame(gpu, FrameCase{c.name, c.width, c.height, c.src, c.dst, c.shape}, false, false, c.fill, 0, rng);
    }
    std::printf("half-float frames (direct_scanout_rgba16f_to_bgrx8), against the CPU reference, both tables:\n");
    for (const Case& c : half_cases)
        for (int e = 0; e < 2; ++e) {
            if (quick && panel_size(c)) break;
            run_frame(gpu, FrameCase{c.name, c.width, c.height, c.src, c.dst, c.shape}, true, e != 0, c.fill, 0, rng);
        }
    // Every half pattern, in every channel, through both tables: 256 x 256 is 65536 pixels.
    std::printf("all 65536 half patterns in every channel, both tables:\n");
    static const char* const channel[3] = {"red", "green", "blue"};
    char name[160];
    for (int e = 0; e < 2; ++e)
        for (uint32_t rotation = 0; rotation < 3; ++rotation) {
            std::snprintf(name, sizeof name, "all 65536 half patterns in %s, 256x256, rows 2060 and 1060 bytes", channel[rotation]);
            run_frame(gpu, FrameCase{name, 256, 256, 2060, 1060, row}, true, e != 0, Fill::kAllPatterns, rotation, rng);
        }
}
} // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        bool quick = false, planner_only = false;
        int i = 1;
        for (; i < argc; ++i) {
            const std::string_view arg = argv[i];
            if (arg == "--quick")
                quick = true;
            else if (arg == "--planner-only")
                planner_only = true;
            else
                break;
        }
        const unsigned left = unsigned(argc - i);
        if (left != (planner_only ? 0u : 1u) || (left && argv[i][0] == '-')) {
            std::printf("usage: direct-scanout-tests LIBRARY.metallib [--quick] | --planner-only [--quick]\n");
            return 2;
        }
        const char* library_path = left ? argv[i] : nullptr;
        std::printf("direct scanout presenter: host verification (%s%s)\n", planner_only ? "planner, half codes and reference" : "all",
                    quick ? ", quick" : "");
        test_rows_fit();
        test_planner();
        test_planner_refusals();
        test_planner_invariants();
        Codes linear, encoded;
        present::build_half_codes(false, linear);
        present::build_half_codes(true, encoded);
        test_half_codes(linear, encoded);
        test_reference();
        test_comparator();
        const uint64_t cpu_checks = g_checks;
        if (!planner_only) test_gpu(library_path, linear, encoded, quick);
        std::printf("direct scanout presenter: %s: %llu checks (%llu of the planner, the codes and the reference, %llu on the GPU), "
                    "%llu failed\n",
                    g_failures ? "FAIL" : "PASS", (unsigned long long)g_checks, (unsigned long long)cpu_checks,
                    (unsigned long long)(g_checks - cpu_checks), (unsigned long long)g_failures);
        return g_failures ? 1 : 0;
    }
}
