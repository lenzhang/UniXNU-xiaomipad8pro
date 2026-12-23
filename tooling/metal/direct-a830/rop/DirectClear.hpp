/* SPDX-License-Identifier: MIT */
#pragma once

#include "../tex/DirectTextureDescriptors.hpp"

#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>

namespace piano::a830::rop {

using ClearWords = std::array<uint32_t, 4>;

// Metal's clear values (MTLClearColor, clearDepth) are doubles, and Metal
// narrows them to float before it converts them; the rules below are the ones
// Apple's driver applies, measured on an M5 Pro with macOS 27.2 by
// tooling/metal/probes/clearconv (73,624 values around every rounding tie,
// each rule exact over its format's samples). The double itself is never
// rounded at the destination width: 0.7 clears RGBA8 to 178, not 179.
//
// The IEEE narrowing to float; outside float's range it is infinite (a C++
// cast of such a double would be undefined).
inline float narrow(double value)
{
    if (std::isnan(value)) return NAN;
    if (std::fabs(value) >= 0x1.ffffffp127) return std::copysign(INFINITY, float(value));
    return float(value);
}

// UNORM 2/8/10/16 bits and the video planes: round(float(v) * max).
inline uint32_t pack_unorm(double value, unsigned bits)
{
    if (std::isnan(value)) return 0;
    return uint32_t(std::round(double(float(std::clamp(value, 0., 1.))) * ((1u << bits) - 1)));
}

// The 16-bit packed UNORM formats (B5G6R5, A1BGR5, BGR5A1, ABGR4): Metal
// rounds the float to binary16 first, then that half to the nearest even
// code (a 0.5 clear leaves the 1-bit alpha at 0).
inline uint32_t pack_unorm_half(double value, unsigned bits)
{
    if (std::isnan(value)) return 0;
    const double half = double(_Float16(float(std::clamp(value, 0., 1.))));
    return uint32_t(std::nearbyint(half * ((1u << bits) - 1)));
}

// SNORM 8/16 bits: round(float(v) * max), symmetric.
inline uint32_t pack_snorm(double value, unsigned bits)
{
    if (std::isnan(value)) return 0;
    const double maximum = double((1u << (bits - 1)) - 1);
    return uint32_t(int32_t(std::round(double(float(std::clamp(value, -1., 1.))) * maximum)));
}

// UNORM depth truncates: floor(float(z) * max). Measured for Depth16Unorm
// (32768/65535 clears to 0x7FFF); Apple silicon has no Depth24Unorm_Stencil8,
// so the 24-bit depth of D24S8 follows the measured 16-bit rule (inferred).
inline uint32_t pack_depth_unorm(double z, unsigned bits)
{
    if (std::isnan(z)) return 0;
    return uint32_t(std::floor(double(float(std::clamp(z, 0., 1.))) * ((1u << bits) - 1)));
}

// The XR sampler decodes color = (code - 384) / 510, so an extended-range
// clear stores the biased 10-bit code rather than ordinary UNORM bits,
// rounded to the nearest even code; NaN is 0.
inline uint32_t xr_code(double value)
{
    if (std::isnan(value)) return 384;
    return uint32_t(std::clamp(std::nearbyint(value * 510 + 384), 0., 1023.));
}

// A linear XR clear: Metal rounds the float to binary16 first. The _sRGB
// components take xr_code(pack_eotf(v)) without that step.
inline uint32_t pack_xr(double value)
{
    return xr_code(std::isnan(value) ? value : double(_Float16(narrow(value))));
}

// The standard sRGB encode, applied to the float of an _sRGB clear's RGB
// components and mirrored for negative values (BGR10_XR_sRGB clears -0.5 to
// code 9). Apple's own curve differs from this exact one by one code at a
// few per cent of the values (51 of 5,095 RGBA8 samples, 219 of 6,066 XR
// channels): not modelled.
inline double pack_eotf(double value)
{
    if (std::isnan(value)) return value;
    const double x = std::fabs(double(narrow(value)));
    return std::copysign(x <= .0031308 ? 12.92 * x : 1.055 * std::pow(x, 1. / 2.4) - .055, value);
}

inline uint32_t depth_clear(tex::Format format, double z, uint32_t stencil)
{
    if (format == tex::Format::depth16_unorm) return pack_depth_unorm(z, 16);
    if (format == tex::Format::depth24_stencil8) return pack_depth_unorm(z, 24) | (stencil << 24);
    // Depth32Float clamps to [0, 1] and keeps a NaN.
    return std::bit_cast<uint32_t>(std::isnan(z) ? narrow(z) : float(std::clamp(z, 0., 1.)));
}

// E5M6/E5M5 have the binary16 exponent and no sign. Metal truncates the
// float's mantissa at the destination precision (0.3 clears R11 to 0x34C).
inline uint32_t pack_ufloat(double value, int fraction)
{
    if (std::isnan(value)) return 63u << (fraction - 1);
    const double x = narrow(value);
    if (x <= 0) return 0;
    if (x >= 65536) return 31u << fraction;
    const int exponent = std::max(-14, std::ilogb(x));
    return ((exponent + 14) << fraction) + uint32_t(std::floor(std::ldexp(x, fraction - exponent)));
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
    const auto uh = [&](unsigned channel, unsigned bits) { return pack_unorm_half(c[channel], bits); };
    switch (format) {
    case F::a8_unorm: return {un(3, 8)};
    case F::b5g6r5_unorm: return {uh(0, 5) | uh(1, 6) << 5 | uh(2, 5) << 11};
    case F::a1bgr5_unorm: case F::bgr5a1_unorm:
        return {uh(0, 5) | uh(1, 5) << 5 | uh(2, 5) << 10 | uh(3, 1) << 15};
    case F::abgr4_unorm: return {uh(0, 4) | uh(1, 4) << 4 | uh(2, 4) << 8 | uh(3, 4) << 12};
    case F::rgb10a2_unorm: case F::bgr10a2_unorm:
        return {un(0, 10) | un(1, 10) << 10 | un(2, 10) << 20 | un(3, 2) << 30};
    case F::rg11b10_float:
        return {pack_ufloat(c[0], 6) | pack_ufloat(c[1], 6) << 11 | pack_ufloat(c[2], 5) << 22};
    case F::rgb9e5_float: {
        // The shared exponent of the largest float; each mantissa truncates.
        for (auto& x : c)
            x = std::isnan(x) ? 0. : std::fmin(65408., std::fmax(0., double(narrow(x))));
        const double peak = std::max({c[0], c[1], c[2]});
        const int exponent = peak ? std::max(-15, 1 + std::ilogb(peak)) : -15;
        const auto channel = [&](double v) { return uint32_t(std::floor(std::ldexp(v, 9 - exponent))); };
        return {channel(c[0]) | channel(c[1]) << 9 | channel(c[2]) << 18 | uint32_t(exponent + 15) << 27};
    }
    case F::bgr10_xr: case F::bgr10_xr_srgb:
        // The swap=1 surface takes logical RGBA; RB places B, G and R in
        // memory and the alpha expand bits stay zero.
        if (format == F::bgr10_xr_srgb)
            return {xr_code(pack_eotf(c[0])) | (xr_code(pack_eotf(c[1])) << 10) |
                    (xr_code(pack_eotf(c[2])) << 20)};
        return {pack_xr(c[0]) | (pack_xr(c[1]) << 10) | (pack_xr(c[2]) << 20)};
    case F::bgra10_xr: case F::bgra10_xr_srgb:
        // 16-bit lanes hold B, G, R and A left-aligned at bit 6; swap 0 keeps
        // the logical order in memory.
        if (format == F::bgra10_xr_srgb)
            return {(xr_code(pack_eotf(c[2])) << 6) | (xr_code(pack_eotf(c[1])) << 22),
                    (xr_code(pack_eotf(c[0])) << 6) | (pack_xr(c[3]) << 22)};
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
        case N::Snorm: value = pack_snorm(x, bits); break;
        case N::Sint: value = uint32_t(int32_t(std::clamp(x, -maximum - 1., maximum))); break;
        case N::Uint: value = uint32_t(std::clamp(x, 0., double(mask))); break;
        // Half clears round the float, not the double (double rounding).
        case N::Float: value = bits == 16 ? std::bit_cast<uint16_t>(_Float16(narrow(c[i]))) :
                                            std::bit_cast<uint32_t>(narrow(c[i])); break;
        default: throw std::invalid_argument("invalid color encoding");
        }
        result[shift / 32] |= (value & mask) << (shift % 32);
    }
    return result;
}

} // namespace piano::a830::rop
