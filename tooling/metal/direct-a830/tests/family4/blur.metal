// SPDX-License-Identifier: MIT
// Project fixture only. Build the same taps as Metal kernels and as ordinary
// CPU code over a pitched view. The oracle uses a separate 2D convolution.
#ifdef __METAL_VERSION__
#include <metal_stdlib>
using namespace metal;
using Input = texture2d<float, access::read>;
using Output = texture2d<float, access::write>;
#define PASS(name) kernel void name(Input src [[texture(0)]], Output dst [[texture(1)]], uint2 p [[thread_position_in_grid]])
#else
#define PASS(name) static void name(const Image& src, Image& dst, uint2 p)
#endif

PASS(panel_downsample)
{
    if (p.x >= dst.get_width() || p.y >= dst.get_height()) return;
    const uint2 a = p * 2;
    const uint2 b = min(a + 1, uint2{src.get_width() - 1, src.get_height() - 1});
    dst.write((src.read(a) + src.read(uint2{a.x, b.y}) + src.read(uint2{b.x, a.y}) + src.read(b)) * 0.25f, p);
}

#ifdef __METAL_VERSION__
static float4 filter5(Input src, uint2 p, int2 step)
#else
static float4 filter5(const Image& src, uint2 p, int2 step)
#endif
{
    const int2 hi = int2{int(src.get_width()) - 1, int(src.get_height()) - 1};
    float4 value = src.read(p) * 6.0f;
    for (int i = -2; i <= 2; ++i) {
        if (!i) continue;
        const int2 q = clamp(int2(p) + i * step, int2(0), hi);
        value += src.read(uint2(q)) * (i * i == 1 ? 4.0f : 1.0f);
    }
    return value * (1.0f / 16.0f);
}

PASS(panel_horizontal)
{
    if (p.x < dst.get_width() && p.y < dst.get_height())
        dst.write(filter5(src, p, int2{1, 0}), p);
}
PASS(panel_vertical)
{
    if (p.x < dst.get_width() && p.y < dst.get_height())
        dst.write(filter5(src, p, int2{0, 1}), p);
}
#undef PASS
