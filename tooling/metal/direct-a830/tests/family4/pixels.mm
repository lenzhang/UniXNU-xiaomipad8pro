/* SPDX-License-Identifier: MIT */
// Offline execution of the fixture arithmetic, including Direct's physical
// tail groups. This does not run AIR, ir3, or an Apple shader.
#include <simd/simd.h>
#include <algorithm>
#include <cassert>
#include <cstdio>
#include "piano_a830_direct.hpp"
#include "AccessOrder.hpp"

using uint2 = simd_uint2;
using int2 = simd_int2;
using float4 = simd_float4;
static uint2 min(uint2 a, uint2 b) { return simd_min(a, b); }
static int2 clamp(int2 p, int2 lo, int2 hi) { return simd_clamp(p, lo, hi); }

struct Image {
    unsigned w, h, pitch;
    std::vector<float4> pixels;
    explicit Image(unsigned w, unsigned h) : w(w), h(h), pitch(w + 5), pixels(pitch * h, float4(-1)) {}
    unsigned get_width() const { return w; }
    unsigned get_height() const { return h; }
    float4 read(uint2 p) const {
        assert(p.x < w && p.y < h);
        return pixels[p.y * pitch + p.x];
    }
    void write(float4 v, uint2 p) {
        assert(p.x < w && p.y < h && pixels[p.y * pitch + p.x].x == -1);
        pixels[p.y * pitch + p.x] = v;
    }
    void check() const {
        for (unsigned i = 0; i < pixels.size(); ++i)
            assert((i % pitch < w) == (pixels[i].x >= 0));
    }
};
#include "blur.metal"

using piano::a830::Size;
namespace detail {
#include "Region.inc"
}
// Supply the packet sink to Engine::prepare_regions's geometry loop.
struct Box {
    Size local;
    int bindings;
    Size groups;
    const int* bound;
    void* indirect = nullptr;
    unsigned offset = 0;
    detail::DispatchRegion region{};
};
static void regions(std::vector<Box>& work, Size grid, Size nominal)
{
    static constexpr int pipeline = 0, bindings = 0, bound = 0;
    const auto variant = [](int, Size local, bool, int) { return local; };
#include "Geometry.inc"
}

static void launch(auto pass, const Image& in, Image& out)
{
    std::vector<Box> boxes;
    regions(boxes, {out.w, out.h, 1}, {32, 32, 1});
    for (const auto& box : boxes) {
        for (unsigned y = 0; y < box.groups[1] * box.local[1]; ++y)
            for (unsigned x = 0; x < box.groups[0] * box.local[0]; ++x)
                pass(in, out, uint2{x + box.region.base[0] * box.region.nominal[0],
                                     y + box.region.base[1] * box.region.nominal[1]});
    }
    out.check();
}

// Fragment reference: one direct convolution over the original image,
// with a clamped 2x2 footprint at each tap. All input fractions are dyadic.
static float4 reference(const Image& src, int x, int y)
{
    constexpr int weight[] = {1, 4, 6, 4, 1};
    float4 sum = float4(0);
    for (int j = -2; j <= 2; ++j)
        for (int i = -2; i <= 2; ++i) {
            const unsigned left = 2 * std::clamp(x + i, 0, int(src.w - 1) / 2);
            const unsigned top = 2 * std::clamp(y + j, 0, int(src.h - 1) / 2);
            for (unsigned k = 0; k < 4; ++k) {
                const auto sx = std::min(left + k % 2, src.w - 1);
                const auto sy = std::min(top + k / 2, src.h - 1);
                sum += src.read(uint2{sx, sy}) * float(weight[i + 2] * weight[j + 2]);
            }
        }
    return sum / 1024.0f;
}

static unsigned panel(unsigned width, unsigned height, unsigned frame)
{
    Image src(width, height);
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x) {
            const bool corner = (x == 0 || x + 1 == width) && (y == 0 || y + 1 == height);
            const float alpha = ((x + y + frame) % 3 + 2) * 0.25f;
            src.write(float4{corner ? alpha : 0, float((x + frame) % 8) / 16,
                             float((y + frame) % 8) / 16, alpha}, uint2{x,y});
        }
    Image down((width + 1) / 2, (height + 1) / 2), tmp(down.w, down.h), final(down.w, down.h);
    launch(panel_downsample, src, down);
    launch(panel_horizontal, down, tmp);
    launch(panel_vertical, tmp, final);
    for (unsigned y = 0; y < final.h; ++y)
        for (unsigned x = 0; x < final.w; ++x) {
            const float4 got = final.read(uint2{x, y}), expected = reference(src, x, y);
            for (unsigned c = 0; c < 4; ++c) assert(got[c] == expected[c]);
        }
    return final.w * final.h;
}

int main()
{
    using namespace piano::a830::order;
    const Access capture{1, 0, 4096, Domain::uche, true, false};
    const Access sample{1, 0, 4096, Domain::uche, false, false};
    const auto reuse = transition(capture, sample, Edge::implicit);
    assert(reuse.order && reuse.waitIdle && reuse.invalidateCche);
    const Access composite{2, 0, 4096, Domain::color, true, false};
    const auto publish = transition(composite, {}, Edge::present);
    assert(publish.order && publish.retire && publish.cleanColor);
    unsigned pixels = 0;
    for (unsigned frame : {0u, 1u})
        for (auto size : {uint2{1,1}, uint2{1,67}, uint2{67,1}, uint2{64,64}, uint2{65,69}, uint2{800,534}})
            pixels += panel(size.x, size.y, frame);
    printf("PASS CPU blur: 12 panels, %u RGBA pixels, padded rows, visibility and retirement plans\n", pixels);
}
