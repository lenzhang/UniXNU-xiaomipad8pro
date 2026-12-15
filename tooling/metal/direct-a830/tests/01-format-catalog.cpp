/* SPDX-License-Identifier: MIT */
#include "tex/FormatCaps.hpp"

#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace piano::a830::tex;

namespace {

void check(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

// The twenty original format cases, projected from the canonical rows with
// the same facts the standalone lookup would carry before CX2 lands.
constexpr std::array<FormatCaps, 20> fixture = {
    project_caps(Format::r8_unorm, 1, 0x03, 0x03, 0xffff, 1, 1, 1, Numeric::Unorm, 0),
    project_caps(Format::rg8_unorm, 2, 0x0f, 0x0f, 0xffff, 2, 1, 1, Numeric::Unorm, 0),
    project_caps(Format::rgba8_unorm, 4, 0x30, 0x30, 0xffff, 4, 1, 1, Numeric::Unorm, 0),
    project_caps(Format::rgba8_srgb, 4, 0x30, 0x30, 0xffff, 4, 1, 1, Numeric::Srgb, 0),
    project_caps(Format::bgra8_unorm, 4, 0x30, 0x30, 0xffff, 4, 1, 1, Numeric::Unorm, 1),
    project_caps(Format::bgra8_srgb, 4, 0x30, 0x30, 0xffff, 4, 1, 1, Numeric::Srgb, 1),
    project_caps(Format::r16_float, 2, 0x17, 0x17, 0xffff, 1, 1, 1, Numeric::Float, 0),
    project_caps(Format::rg16_float, 4, 0x45, 0x45, 0xffff, 2, 1, 1, Numeric::Float, 0),
    project_caps(Format::rgba16_float, 8, 0x62, 0x62, 0xffff, 4, 1, 1, Numeric::Float, 0),
    project_caps(Format::r32_float, 4, 0x4a, 0x4a, 0xffff, 1, 1, 1, Numeric::Float, 0),
    project_caps(Format::rg32_float, 8, 0x67, 0x67, 0xffff, 2, 1, 1, Numeric::Float, 0),
    project_caps(Format::rgba32_float, 16, 0x82, 0x82, 0xffff, 4, 1, 1, Numeric::Float, 0),
    project_caps(Format::r32_uint, 4, 0x4b, 0x4b, 0xffff, 1, 1, 1, Numeric::Uint, 0),
    project_caps(Format::r32_sint, 4, 0x4c, 0x4c, 0xffff, 1, 1, 1, Numeric::Sint, 0),
    project_caps(Format::depth32_float, 4, 0x4a, 0x4a, 0xffff, 1, 1, 1, Numeric::Depth, 0),
    project_caps(Format::bgr10a2_unorm, 4, 0x36, 0x37, 0xffff, 4, 1, 1, Numeric::Unorm, 1),
    project_caps(Format::r16_uint, 2, 0x18, 0x18, 0xffff, 1, 1, 1, Numeric::Uint, 0),
    project_caps(Format::rgba8_uint, 4, 0x33, 0x33, 0xffff, 4, 1, 1, Numeric::Uint, 0),
    project_caps(Format::bgr10_xr, 4, 0x36, 0x37, 0xffff, 3, 1, 1, Numeric::XR, 1),
    project_caps(Format::bgra10_xr, 8, 0x60, 0x60, 0xffff, 4, 1, 1, Numeric::XR, 0),
};

constexpr const FormatCaps* fixture_caps(Format format)
{
    for (const auto& row : fixture)
        if (row.key == format)
            return &row;
    return nullptr;
}

void enumerate_keys()
{
    check(fixture.size() == 20, "the fixture carries twenty rows");
    for (const auto& row : fixture) {
        check(fixture_caps(row.key) == &row, "the fixture lookup resolves every key");
        check(caps(row.key) != nullptr, "the table lookup resolves every key");
    }
    for (std::size_t i = 0; i < fixture.size(); ++i)
        for (std::size_t j = i + 1; j < fixture.size(); ++j)
            check(fixture[i].key != fixture[j].key, "the fixture keys are unique");
    check(caps(static_cast<Format>(0x7fffffff)) == nullptr, "an unknown cast returns nullptr");
    check(fixture_caps(static_cast<Format>(0x7fffffff)) == nullptr, "an unknown fixture cast returns nullptr");
}

void fixture_matches_table()
{
    for (const auto& row : fixture) {
        const FormatInfo& info = format_info(row.key);
        check(row.bytes == uint8_t(info.bytes), "bytes match the canonical row");
        check(row.bw == uint8_t(info.block_width), "block width matches");
        check(row.bh == uint8_t(info.block_height), "block height matches");
        check(row.sp == uint16_t(info.hw_format), "the sample encoding matches");
        check(row.rb == uint16_t(info.rb()), "the render encoding matches");
        check(row.srgb == (info.numeric == Numeric::Srgb), "the transfer function matches");
        check(row.integer == info.integer(), "the numeric class matches");
        check(row.swapRB == (info.swap == 1), "the R/B swap matches");
        check(row.swizzleRB == (info.swap == 3), "the swizzle matches");
        check(row.aspects == aspect_of(row.key), "the aspect mask matches");
        check(uint32_t((row.viewClass >> 5) & 7) == info.channels, "the channel count matches");
    }
}

void row_widths()
{
    check(rowBytes(*caps(Format::bgra8_unorm), 17) == 68, "BGRA8 at width 17 is 68 bytes");
    check(rowBytes(*caps(Format::rgba16_float), 17) == 136, "RGBA16Float at width 17 is 136 bytes");
    check(rowBytes(*caps(Format::bgr10_xr), 17) == 68, "BGR10_XR at width 17 is 68 bytes");
    check(rowBytes(*caps(Format::bgra10_xr), 17) == 136, "BGRA10_XR at width 17 is 136 bytes");
    // A synthetic 4x4 block of 16 bytes: width 5 spans two blocks.
    const FormatCaps synthetic =
        project_caps(Format::r8_unorm, 16, 0x03, 0x03, 0xffff, 1, 4, 4, Numeric::Unorm, 0);
    check(rowBytes(synthetic, 5) == 32, "a synthetic 4x4/16 block row at width 5 is 32 bytes");
    check(rowBytes(synthetic, 4) == 16, "the same row at width 4 is one block");
}

void copy_classes()
{
    const FormatCaps* linear = caps(Format::bgra8_unorm);
    const FormatCaps* srgb = caps(Format::bgra8_srgb);
    check(linear->copyClass == srgb->copyClass, "BGRA sRGB and linear share the copy class");
    check(srgb->srgb && !linear->srgb, "only the sRGB row carries the transfer function");
    check(linear->viewClass == srgb->viewClass, "the pair shares the view class");
}

void aspect_and_paths()
{
    const FormatCaps* d32 = caps(Format::depth32_float);
    check(d32->aspects == uint8_t(AspectMask::depth), "D32 has depth only");
    const FormatCaps* r32 = caps(Format::r32_uint);
    check(r32->filter == Path::none, "R32Uint has no linear filtering");
    check(r32->blend == Path::none, "R32Uint has no blending");
    check(r32->integer, "R32Uint is an integer numeric class");
}

void r16_plane_projections()
{
    const FormatCaps* r16 = caps(Format::r16_unorm);
    check(r16 != nullptr, "the R16Unorm row exists");
    Projection facts{Format::r16_unorm, 10, 6, 0, 0, 1, uint8_t(Numeric::Unorm),
                     {uint8_t(Swizzle::red), uint8_t(Swizzle::green), uint8_t(Swizzle::blue),
                      uint8_t(Swizzle::alpha)}};
    auto p010 = project(PlaneKey{'P010', 0, uint8_t(AspectMask::color)}, *r16, facts);
    check(p010.has_value() && p010->bits == 10 && p010->lsb == 6, "P010 carries 10 bits shifted 6");
    facts.bits = 12;
    facts.lsb = 4;
    auto p012 = project(PlaneKey{'P012', 0, uint8_t(AspectMask::color)}, *r16, facts);
    check(p012.has_value() && p012->bits == 12 && p012->lsb == 4, "P012 carries 12 bits shifted 4");
    check(project(PlaneKey{'P010', 0, uint8_t(AspectMask::color)}, *r16, facts).has_value() &&
              project(PlaneKey{'P012', 0, uint8_t(AspectMask::color)}, *r16, facts).has_value(),
          "one R16 row serves both surface codes");
    facts.lsb = 6;
    check(!project(PlaneKey{'P010', 0, uint8_t(AspectMask::color)}, *r16, facts).has_value(),
          "12 bits shifted 6 does not fit a 16-bit container");
    facts.lsb = 4;
    check(!project(PlaneKey{'P010', 2, uint8_t(AspectMask::color)}, *r16, facts).has_value(),
          "plane two is missing from a two-plane code");
    check(!project(PlaneKey{'P010', 0, uint8_t(AspectMask::depth)}, *r16, facts).has_value(),
          "a color row has no depth aspect");
}

void chroma_subsample()
{
    const FormatCaps* chroma = caps(Format::rg16_unorm);
    check(chroma != nullptr, "the RG16Unorm row exists");
    Projection facts{Format::rg16_unorm, 8, 0, 1, 1, 2, uint8_t(Numeric::Unorm),
                     {uint8_t(Swizzle::red), uint8_t(Swizzle::green), uint8_t(Swizzle::blue),
                      uint8_t(Swizzle::alpha)}};
    auto plane = project(PlaneKey{'P010', 1, uint8_t(AspectMask::color)}, *chroma, facts);
    check(plane.has_value() && plane->xShift == 1 && plane->yShift == 1,
          "the chroma plane carries both subsampling shifts");
    // A 17x9 luma extent gives 9x5 chroma at one-bit shifts.
    const uint32_t luma_width = 17, luma_height = 9;
    const uint32_t chroma_width =
        (luma_width + (uint32_t(1) << plane->xShift) - 1) >> plane->xShift;
    const uint32_t chroma_height =
        (luma_height + (uint32_t(1) << plane->yShift) - 1) >> plane->yShift;
    check(chroma_width == 9 && chroma_height == 5, "17x9 luma gives 9x5 chroma");
}

void depth_stencil_aspects()
{
    const FormatCaps* d24s8 = caps(Format::depth24_stencil8);
    check(d24s8->aspects == (uint8_t(AspectMask::depth) | uint8_t(AspectMask::stencil)),
          "D24S8 carries both aspects");
    Projection depth_facts{Format::depth24_stencil8, 24, 0, 0, 0, 1, uint8_t(Numeric::Depth),
                           {uint8_t(Swizzle::red), 0, 0, 0}};
    Projection stencil_facts{Format::stencil8, 8, 0, 0, 0, 1, uint8_t(Numeric::Stencil),
                             {uint8_t(Swizzle::red), 0, 0, 0}};
    check(project(PlaneKey{0, 0, uint8_t(AspectMask::depth)}, *d24s8, depth_facts).has_value(),
          "D24 projects its depth aspect");
    check(project(PlaneKey{0, 0, uint8_t(AspectMask::stencil)}, *d24s8, stencil_facts).has_value(),
          "D24S8 projects its stencil aspect");
    const FormatCaps* s8 = caps(Format::stencil8);
    check(project(PlaneKey{0, 0, uint8_t(AspectMask::stencil)}, *s8, stencil_facts).has_value(),
          "S8 projects its stencil aspect");
    check(!project(PlaneKey{0, 0, uint8_t(AspectMask::depth)}, *s8, stencil_facts).has_value(),
          "S8 has no depth aspect");
    const FormatCaps* d32 = caps(Format::depth32_float);
    check(!project(PlaneKey{0, 0, uint8_t(AspectMask::stencil)}, *d32, depth_facts).has_value(),
          "D32 has no stencil aspect");
}

void swapped_and_packed()
{
    // Swapped chroma: the surface mapping orders V before U.
    const FormatCaps* chroma = caps(Format::rg16_unorm);
    Projection swapped{Format::rg16_unorm, 8, 0, 1, 1, 2, uint8_t(Numeric::Unorm),
                       {uint8_t(Swizzle::green), uint8_t(Swizzle::red), uint8_t(Swizzle::blue),
                        uint8_t(Swizzle::alpha)}};
    auto plane = project(PlaneKey{'P010', 1, uint8_t(AspectMask::color)}, *chroma, swapped);
    check(plane.has_value() && plane->map[0] == uint8_t(Swizzle::green) &&
              plane->map[1] == uint8_t(Swizzle::red),
          "swapped chroma keeps the caller's component order");
    // Unequal packed channel widths: RGB10A2 packs 10/10/10/2 bits in four
    // bytes, so the plane bound is the block container, not one byte per
    // channel.
    const FormatCaps* packed = caps(Format::rgb10a2_unorm);
    Projection ten{Format::rgb10a2_unorm, 10, 0, 0, 0, 4, uint8_t(Numeric::Unorm),
                   {uint8_t(Swizzle::red), uint8_t(Swizzle::green), uint8_t(Swizzle::blue),
                    uint8_t(Swizzle::alpha)}};
    auto plane10 = project(PlaneKey{0, 0, uint8_t(AspectMask::color)}, *packed, ten);
    check(plane10.has_value() && plane10->bits == 10 && plane10->channels == 4,
          "packed 10-bit components fit the four-byte block container");
}

} // namespace

int main()
{
    struct Test { std::string_view name; void (*run)(); };
    constexpr Test tests[] = {
        {"twenty original keys", enumerate_keys},
        {"fixture matches the canonical table", fixture_matches_table},
        {"row widths", row_widths},
        {"copy classes", copy_classes},
        {"aspects and paths", aspect_and_paths},
        {"R16 plane projections", r16_plane_projections},
        {"chroma subsampling", chroma_subsample},
        {"depth and stencil aspects", depth_stencil_aspects},
        {"swapped chroma and packed widths", swapped_and_packed},
    };
    std::size_t passed = 0;
    for (const auto& test : tests) {
        try {
            test.run();
            ++passed;
            std::cout << "PASS " << test.name << '\n';
        } catch (const std::exception& error) {
            std::cerr << "FAIL " << test.name << " - " << error.what() << '\n';
        }
    }
    std::cout << passed << '/' << std::size(tests) << " cases passed\n";
    return passed != std::size(tests);
}