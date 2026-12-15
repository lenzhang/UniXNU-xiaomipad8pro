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

// The XR sampler decodes color = (code - 384) / 510, so an extended-range
// clear stores the biased 10-bit code rather than ordinary UNORM bits.
inline uint32_t pack_xr(double value)
{
    if (std::isnan(value)) return 0;
    return uint32_t(std::clamp(std::round(value * 510 + 384), 0., 1023.));
}

// The standard sRGB EOTF, applied to the RGB components of an _sRGB clear.
inline double pack_eotf(double value)
{
    return value <= .0031308 ? 12.92 * value : 1.055 * std::pow(value, 1. / 2.4) - .055;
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
    // The extended-range rows are not FormatInfo::color(), but RB clears them
    // as plain UNORM carriers with the bias applied in the value.
    const bool xr = info.numeric == N::XR;
    if (!info.color() && !xr)
        throw std::invalid_argument("format has no color clear");
    if (info.numeric == N::Srgb)
        for (unsigned i = 0; i < 3; ++i)
            c[i] = pack_eotf(c[i]);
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
    case F::bgr10_xr: case F::bgr10_xr_srgb:
        // The swap=1 surface takes logical RGBA; RB places B, G and R in
        // memory and the alpha expand bits stay zero.
        if (format == F::bgr10_xr_srgb)
            for (unsigned i = 0; i < 3; ++i)
                c[i] = pack_eotf(c[i]);
        return {pack_xr(c[0]) | (pack_xr(c[1]) << 10) | (pack_xr(c[2]) << 20)};
    case F::bgra10_xr: case F::bgra10_xr_srgb:
        // 16-bit lanes hold B, G, R and A left-aligned at bit 6; swap 0 keeps
        // the logical order in memory.
        if (format == F::bgra10_xr_srgb)
            for (unsigned i = 0; i < 3; ++i)
                c[i] = pack_eotf(c[i]);
        return {(pack_xr(c[2]) << 6) | (pack_xr(c[1]) << 22),
                (pack_xr(c[0]) << 6) | (pack_xr(c[3]) << 22)};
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
