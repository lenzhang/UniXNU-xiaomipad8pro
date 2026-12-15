/* SPDX-License-Identifier: MIT */
#pragma once

#include "../tex/DirectTextureDescriptors.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace piano::a830::rop {

using ClearWords = std::array<uint32_t, 4>;

inline uint32_t pack_unorm(double value, unsigned bits)
{
    if (std::isnan(value)) return 0;
    return uint32_t(std::round(std::clamp(value, 0., 1.) * ((1u << bits) - 1)));
}

inline uint32_t depth_clear(tex::Format format, double z, uint32_t stencil)
{
    if (format == tex::Format::depth16_unorm) return pack_unorm(z, 16);
    if (format == tex::Format::depth24_stencil8) return pack_unorm(z, 24) | (stencil << 24);
    return std::bit_cast<uint32_t>(float(z));
}

// E5M6/E5M5 have the binary16 exponent and no sign. Round once at the
// destination precision, allowing mantissa carry into the exponent.
inline uint32_t pack_ufloat(double value, int fraction)
{
    if (std::isnan(value)) return 63u << (fraction - 1);
    if (value <= 0) return 0;
    if (value >= 65536) return 31u << fraction;
    const int exponent = std::max(-14, std::ilogb(value));
    return ((exponent + 14) << fraction) + uint32_t(std::nearbyint(std::ldexp(value, fraction - exponent)));
}

// RB_RESOLVE_CLEAR_COLOR uses logical RGBA. RB performs the surface swap.
inline ClearWords pack_clear(tex::Format format, std::array<double, 4> c)
{
    using F = tex::Format;
    using N = tex::Numeric;
    const auto& info = tex::format_info(format);
    if (!info.color())
        throw std::invalid_argument("format has no color clear");
    if (info.numeric == N::Srgb)
        for (unsigned i = 0; i < 3; ++i)
            c[i] = c[i] <= .0031308 ? 12.92 * c[i] : 1.055 * std::pow(c[i], 1. / 2.4) - .055;
    const auto un = [&](unsigned channel, unsigned bits) { return pack_unorm(c[channel], bits); };
    switch (format) {
    case F::a8_unorm: return {un(3, 8)};
    case F::b5g6r5_unorm: return {un(0, 5) | un(1, 6) << 5 | un(2, 5) << 11};
    case F::a1bgr5_unorm: case F::bgr5a1_unorm:
        return {un(0, 5) | un(1, 5) << 5 | un(2, 5) << 10 | un(3, 1) << 15};
    case F::abgr4_unorm: return {un(0, 4) | un(1, 4) << 4 | un(2, 4) << 8 | un(3, 4) << 12};
    case F::rgb10a2_unorm: case F::bgr10a2_unorm:
        return {un(0, 10) | un(1, 10) << 10 | un(2, 10) << 20 | un(3, 2) << 30};
    case F::rg11b10_float:
        return {pack_ufloat(c[0], 6) | pack_ufloat(c[1], 6) << 11 | pack_ufloat(c[2], 5) << 22};
    case F::rgb9e5_float: {
        for (auto& x : c)
            x = std::fmin(65408., std::fmax(0., x));
        const double peak = std::max({c[0], c[1], c[2]});
        int exponent = peak ? std::max(-15, 1 + std::ilogb(peak)) : -15;
        const auto channel = [&](double v) { return uint32_t(std::round(std::ldexp(v, 9 - exponent))); };
        if (channel(peak) == 512) ++exponent;
        return {channel(c[0]) | channel(c[1]) << 9 | channel(c[2]) << 18 | uint32_t(exponent + 15) << 27};
    }
    default: break;
    }

    ClearWords result{};
    for (unsigned i = 0; i < info.channels; ++i) {
        const bool ten = format == F::rgb10a2_uint;
        const unsigned bits = ten ? (i == 3 ? 2 : 10) : info.bytes * 8 / info.channels;
        const unsigned shift = i * (ten ? 10 : bits);
        const uint32_t mask = UINT32_MAX >> (32 - bits);
        const double x = std::isnan(c[i]) ? 0 : c[i];
        const double maximum = mask >> 1;
        uint32_t value;
        switch (info.numeric) {
        case N::Unorm: case N::Srgb: value = un(i, bits); break;
        case N::Snorm: value = uint32_t(int32_t(std::round(std::clamp(x, -1., 1.) * maximum))); break;
        case N::Sint: value = uint32_t(int32_t(std::clamp(x, -maximum - 1., maximum))); break;
        case N::Uint: value = uint32_t(std::clamp(x, 0., double(mask))); break;
        case N::Float: value = bits == 16 ? std::bit_cast<uint16_t>(_Float16(c[i])) :
                                            std::bit_cast<uint32_t>(float(c[i])); break;
        default: throw std::invalid_argument("invalid color encoding");
        }
        result[shift / 32] |= (value & mask) << (shift % 32);
    }
    return result;
}

} // namespace piano::a830::rop
