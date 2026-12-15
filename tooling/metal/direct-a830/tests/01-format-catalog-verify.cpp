/* SPDX-License-Identifier: MIT */
// Independent verification of the format-catalog projection (design brief 01).
// Expected values come from the brief's acceptance list and the real Mesa
// reference at dbfb907dbf0:
//   src/freedreno/fdl/fd6_format_table.c   (color table .rb and .swap fields)
//   src/freedreno/registers/adreno/a6xx_enums.xml (FMT6_* texture encodings)
//   src/freedreno/registers/adreno/adreno_common.xml (a3xx_color_swap)
//   src/freedreno/vulkan/tu_formats.cc     (linear filtering, blend bits)
// No private sample line is copied into this fixture.

#include "tex/FormatCaps.hpp"

#include <cstdio>
#include <cstdint>
#include <type_traits>

using namespace piano::a830::tex;

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        ++checks;                                                         \
        if (!(cond)) {                                                    \
            ++failures;                                                   \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
        }                                                                 \
    } while (false)

// --- interface shape the brief mandates -------------------------------------
static_assert(uint8_t(AspectMask::color) == 1);
static_assert(uint8_t(AspectMask::depth) == 2);
static_assert(uint8_t(AspectMask::stencil) == 4);
static_assert(uint8_t(Path::none) == 0 && uint8_t(Path::native) == 1 &&
              uint8_t(Path::shader) == 2 && uint8_t(Path::staged) == 3);
static_assert(std::is_same_v<decltype(FormatCaps::key), Format>);
static_assert(std::is_same_v<decltype(FormatCaps::viewClass), uint16_t>);
static_assert(std::is_same_v<decltype(FormatCaps::copyClass), uint16_t>);
static_assert(std::is_same_v<decltype(FormatCaps::bw), uint8_t>);
static_assert(std::is_same_v<decltype(FormatCaps::bh), uint8_t>);
static_assert(std::is_same_v<decltype(FormatCaps::bytes), uint8_t>);
static_assert(std::is_same_v<decltype(FormatCaps::aspects), uint8_t>);
static_assert(std::is_same_v<decltype(FormatCaps::srgb), bool>);
static_assert(std::is_same_v<decltype(FormatCaps::integer), bool>);
static_assert(std::is_same_v<decltype(FormatCaps::swapRB), bool>);
static_assert(std::is_same_v<decltype(FormatCaps::swizzleRB), bool>);
static_assert(std::is_same_v<decltype(FormatCaps::sp), uint16_t>);
static_assert(std::is_same_v<decltype(FormatCaps::rb), uint16_t>);
static_assert(std::is_same_v<decltype(FormatCaps::r2d), uint16_t>);
static_assert(std::is_same_v<decltype(FormatCaps::sample), Path>);
static_assert(std::is_same_v<decltype(FormatCaps::filter), Path>);
static_assert(std::is_same_v<decltype(FormatCaps::store), Path>);
static_assert(std::is_same_v<decltype(FormatCaps::render), Path>);
static_assert(std::is_same_v<decltype(FormatCaps::blend), Path>);
static_assert(std::is_same_v<decltype(FormatCaps::blit), Path>);
static_assert(std::is_same_v<decltype(caps(Format::rgba8_unorm)), const FormatCaps*>);
static_assert(std::is_nothrow_invocable_r_v<const FormatCaps*, decltype(caps) &, Format>);
static_assert(std::is_same_v<decltype(rowBytes(std::declval<const FormatCaps&>(), uint32_t{})), uint64_t>);
static_assert(std::is_same_v<decltype(PlaneKey::surfaceCode), uint32_t>);
static_assert(std::is_same_v<decltype(PlaneKey::plane), uint8_t>);
static_assert(std::is_same_v<decltype(PlaneKey::aspect), uint8_t>);
static_assert(std::is_same_v<decltype(Projection::physical), Format>);
static_assert(std::is_same_v<decltype(Projection::bits), uint8_t>);
static_assert(std::is_same_v<decltype(Projection::lsb), uint8_t>);
static_assert(std::is_same_v<decltype(Projection::xShift), uint8_t>);
static_assert(std::is_same_v<decltype(Projection::yShift), uint8_t>);
static_assert(std::is_same_v<decltype(Projection::channels), uint8_t>);
static_assert(std::is_same_v<decltype(Projection::numeric), uint8_t>);
static_assert(std::is_same_v<decltype(Projection::map), uint8_t[4]>);
static_assert(std::is_same_v<decltype(project(std::declval<const PlaneKey&>(),
                                              std::declval<const FormatCaps&>(),
                                              std::declval<Projection>())),
                              std::optional<Projection>>);
// The AspectMask is distinct from CX2's tex::Aspect selector; the selector
// must keep resolving to CX2's enumeration (all/depth/stencil), never be
// redeclared by this job.
static_assert(static_cast<int>(Aspect::all) == 0 &&
              static_cast<int>(Aspect::depth) == 1 &&
              static_cast<int>(Aspect::stencil) == 2);

// --- Mesa reference constants -----------------------------------------------
// FMT6_* encodings from a6xx_enums.xml at dbfb907dbf0.
static constexpr uint16_t M_A8_UNORM = 0x02;
static constexpr uint16_t M_R8 = 0x03;
static constexpr uint16_t M_RG8 = 0x0f;
static constexpr uint16_t M_R16 = 0x15;
static constexpr uint16_t M_R16_FLOAT = 0x17;
static constexpr uint16_t M_R16_UINT = 0x18;
static constexpr uint16_t M_RGB565 = 0x0e;
static constexpr uint16_t M_5551 = 0x0a;
static constexpr uint16_t M_RGBA8 = 0x30;
static constexpr uint16_t M_RGBA8_UINT = 0x33;
static constexpr uint16_t M_10_10_10_2 = 0x36;
static constexpr uint16_t M_10_10_10_2_DEST = 0x37;  // the RB encoding for 10_10_10_2
static constexpr uint16_t M_10_10_10_2_UINT = 0x3a;
static constexpr uint16_t M_9_9_9_E5 = 0x35;
static constexpr uint16_t M_11_11_10 = 0x42;
static constexpr uint16_t M_32_FLOAT = 0x4a;
static constexpr uint16_t M_32_UINT = 0x4b;
static constexpr uint16_t M_32_SINT = 0x4c;
static constexpr uint16_t M_16_16_UNORM = 0x43;
static constexpr uint16_t M_16_16_FLOAT = 0x45;
static constexpr uint16_t M_16_16_16_16_UNORM = 0x60;
static constexpr uint16_t M_16_16_16_16_FLOAT = 0x62;
static constexpr uint16_t M_S8 = 0x05;
static constexpr uint16_t M_Z24S8 = 0xa0;
static constexpr uint16_t M_ASTC_4x4 = 0xc1;
static constexpr uint16_t M_ETC2_RGB8 = 0xb0;
static constexpr uint16_t M_DXT1 = 0xb3;
static constexpr uint16_t M_BPTC = 0xc0;
static constexpr uint16_t M_RGTC1_FAST = 0xb7;
static constexpr uint16_t M_YUYV = 0x8d;   // FMT6_R8G8R8B8_422_UNORM
static constexpr uint16_t M_UYVY = 0x8c;   // FMT6_G8R8B8R8_422_UNORM
// The color table (fd6_format_table.c) gives a NONE rb field to every
// blocked row, so the RB encoding is absent.
static constexpr uint16_t M_RB_ABSENT = 0xffff;

static void expect_encoding(Format f, uint16_t sp, uint16_t rb, bool swapRB, bool swizzleRB)
{
    const FormatCaps* c = caps(f);
    CHECK(c != nullptr);
    if (!c) return;
    CHECK(c->key == f);
    CHECK(c->sp == sp);
    CHECK(c->rb == rb);
    CHECK(c->swapRB == swapRB);
    CHECK(c->swizzleRB == swizzleRB);
    CHECK(c->r2d == 0xffff);  // CX2 rows carry no R2D encoding yet
}

static Projection facts(Format physical, uint8_t bits, uint8_t lsb, uint8_t xShift,
                        uint8_t yShift, uint8_t channels, uint8_t numeric,
                        uint8_t m0, uint8_t m1, uint8_t m2, uint8_t m3)
{
    return Projection{physical, bits, lsb, xShift, yShift, channels, numeric,
                      {m0, m1, m2, m3}};
}

static bool same(const Projection& a, const Projection& b)
{
    return a.physical == b.physical && a.bits == b.bits && a.lsb == b.lsb &&
           a.xShift == b.xShift && a.yShift == b.yShift && a.channels == b.channels &&
           a.numeric == b.numeric && a.map[0] == b.map[0] && a.map[1] == b.map[1] &&
           a.map[2] == b.map[2] && a.map[3] == b.map[3];
}

// Independent ceil form (the implementation's division is written differently).
static uint64_t expect_row_bytes(uint32_t width, uint32_t bw, uint32_t bytesPerBlock)
{
    const uint64_t blocks = width / bw + (width % bw != 0 ? 1u : 0u);
    return blocks * bytesPerBlock;
}

static uint32_t chroma_ceil(uint32_t extent) { return extent / 2 + (extent % 2 != 0 ? 1u : 0u); }

int main()
{
    // A derived projection, never a second format list.
    CHECK(std::size(caps_table) == std::size(format_table));
    for (std::size_t i = 0; i < std::size(format_table); ++i)
        CHECK(caps_table[i].key == format_table[i].format);

    // Brief: enumerate 20 unique keys; unknown cast returns nullptr.
    CHECK(std::size(format_table) >= 20);
    for (int i = 0; i < 20; ++i)
        CHECK(caps(format_table[i].format) != nullptr);
    for (int i = 0; i < 20; ++i)
        for (int j = i + 1; j < 20; ++j)
            CHECK(format_table[i].format != format_table[j].format);
    CHECK(caps(static_cast<Format>(9999)) == nullptr);
    CHECK(caps(static_cast<Format>(0x7fff0000)) == nullptr);

    // Brief rowBytes acceptance; ceil division in 64 bits.
    CHECK(rowBytes(*caps(Format::bgra8_unorm), 17) == 68);
    CHECK(rowBytes(*caps(Format::rgba16_float), 17) == 136);
    CHECK(rowBytes(*caps(Format::bgr10_xr), 17) == 68);
    CHECK(rowBytes(*caps(Format::bgra10_xr), 17) == 136);
    CHECK(rowBytes(*caps(Format::astc_4x4_srgb), 5) == 32);
    for (Format f : {Format::astc_4x4_srgb, Format::astc_12x12_srgb, Format::bc1_rgba,
                     Format::gbgr422, Format::bgrg422}) {
        const FormatCaps* c = caps(f);
        CHECK(c != nullptr);
        if (!c) continue;
        for (uint32_t w : {1u, 2u, 3u, 4u, 5u, 6u, 7u, 13u, 64u, 127u, 1024u})
            CHECK(rowBytes(*c, w) == expect_row_bytes(w, c->bw, c->bytes));
    }
    CHECK(rowBytes(*caps(Format::astc_12x12_srgb), 4294967295u) == 357913942ull * 16ull);
    CHECK(rowBytes(*caps(Format::bgra8_unorm), 0) == 0);

    // Synthetic 4x4/16 block row through the constexpr projection function
    // the brief mandates; it is not part of the production table.
    constexpr FormatCaps synth = project_caps(static_cast<Format>(0x9abc), 16,
                                              M_ASTC_4x4, M_RB_ABSENT, 0xffff, 4, 4, 4,
                                              Numeric::Unorm, 0);
    CHECK(synth.bw == 4 && synth.bh == 4 && synth.bytes == 16);
    CHECK(rowBytes(synth, 5) == 32);
    CHECK(rowBytes(synth, 1) == 16);
    CHECK(rowBytes(synth, 8) == 32);
    CHECK(rowBytes(synth, 9) == 48);
    CHECK(rowBytes(synth, 0) == 0);
    CHECK(caps(static_cast<Format>(0x9abc)) == nullptr);
    // BGRA sRGB and linear share the copy class; only one carries srgb.
    const FormatCaps* lin = caps(Format::bgra8_unorm);
    const FormatCaps* srgb = caps(Format::bgra8_srgb);
    CHECK(srgb->copyClass == lin->copyClass);
    CHECK(srgb->aspects == lin->aspects);
    CHECK(srgb->integer == false && lin->integer == false);
    CHECK(srgb->srgb == true);
    CHECK(lin->srgb == false);
    CHECK(srgb->swapRB == true);   // Mesa line 183 keeps WXYZ for B8G8R8A8_SRGB
    CHECK(caps(Format::rgba8_srgb)->srgb == true);
    CHECK(caps(Format::rgba8_unorm)->srgb == false);
    CHECK(caps(Format::rgba8_srgb)->swapRB == false);
    // The transfer function stays separate from the numeric class on the XR
    // pair: CX2 keeps 554/555 and 552/553 rows precisely because the Metal
    // names differ; the projection must carry the sRGB variant's transfer.
    CHECK(caps(Format::bgr10_xr)->srgb == false);
    CHECK(caps(Format::bgr10_xr_srgb)->srgb == true);
    CHECK(caps(Format::bgra10_xr)->srgb == false);
    CHECK(caps(Format::bgra10_xr_srgb)->srgb == true);
    CHECK(caps(Format::bgr10_xr_srgb)->integer == false);

    // Encodings and swaps against the real Mesa color and SP tables.
    expect_encoding(Format::rgba8_unorm, M_RGBA8, M_RGBA8, false, false);           // VTC line 170 WZYX
    expect_encoding(Format::bgra8_unorm, M_RGBA8, M_RGBA8, true, false);            // line 181 WXYZ
    expect_encoding(Format::bgra8_srgb, M_RGBA8, M_RGBA8, true, false);             // line 183 WXYZ
    expect_encoding(Format::rgba8_srgb, M_RGBA8, M_RGBA8, false, false);            // line 172 WZYX
    expect_encoding(Format::r8_unorm, M_R8, M_R8, false, false);                    // VTC line 46
    expect_encoding(Format::r8_srgb, M_R8, M_R8, false, false);                     // _TC line 52
    expect_encoding(Format::a8_unorm, M_A8_UNORM, M_A8_UNORM, false, false);        // _TC line 55
    expect_encoding(Format::rg8_unorm, M_RG8, M_RG8, false, false);                 // VTC line 97
    expect_encoding(Format::rg8_srgb, M_RG8, M_RG8, false, false);                  // _TC line 103
    expect_encoding(Format::r16_unorm, M_R16, M_R16, false, false);                 // VTC line 72
    expect_encoding(Format::r16_float, M_R16_FLOAT, M_R16_FLOAT, false, false);     // VTC line 78
    expect_encoding(Format::r16_uint, M_R16_UINT, M_R16_UINT, false, false);        // VTC line 74
    expect_encoding(Format::r32_float, M_32_FLOAT, M_32_FLOAT, false, false);       // VTC line 143
    expect_encoding(Format::r32_uint, M_32_UINT, M_32_UINT, false, false);          // VTC line 139
    expect_encoding(Format::r32_sint, M_32_SINT, M_32_SINT, false, false);          // VTC line 140
    expect_encoding(Format::rg16_float, M_16_16_FLOAT, M_16_16_FLOAT, false, false);// VTC R16G16_FLOAT
    expect_encoding(Format::rg16_unorm, M_16_16_UNORM, M_16_16_UNORM, false, false);// VTC line 156
    expect_encoding(Format::rgba16_float, M_16_16_16_16_FLOAT, M_16_16_16_16_FLOAT,
                    false, false);                                                  // VTC line 256
    expect_encoding(Format::rgba8_uint, M_RGBA8_UINT, M_RGBA8_UINT, false, false);  // VTC line 176
    // rb = 10_10_10_2_UNORM_DEST for both orders (table lines 209/210).
    expect_encoding(Format::bgr10_xr, M_10_10_10_2, M_10_10_10_2_DEST, true, false);
    expect_encoding(Format::bgr10_xr_srgb, M_10_10_10_2, M_10_10_10_2_DEST, true, false);
    expect_encoding(Format::bgra10_xr, M_16_16_16_16_UNORM, M_16_16_16_16_UNORM, false, false);
    expect_encoding(Format::bgra10_xr_srgb, M_16_16_16_16_UNORM, M_16_16_16_16_UNORM, false, false);
    expect_encoding(Format::rgb10a2_unorm, M_10_10_10_2, M_10_10_10_2_DEST, false, false);
    expect_encoding(Format::bgr10a2_unorm, M_10_10_10_2, M_10_10_10_2_DEST, true, false);
    expect_encoding(Format::rgb10a2_uint, M_10_10_10_2_UINT, M_10_10_10_2_UINT, false, false);
    expect_encoding(Format::rg11b10_float, M_11_11_10, M_11_11_10, false, false);   // VTC line 223
    expect_encoding(Format::rgb9e5_float, M_9_9_9_E5, M_9_9_9_E5, false, false);    // _TC line 224
    expect_encoding(Format::depth32_float, M_32_FLOAT, M_32_FLOAT, false, false);   // _TC line 229
    expect_encoding(Format::depth16_unorm, M_R16, M_R16, false, false);             // _TC line 79
    expect_encoding(Format::stencil8, M_S8, M_S8, false, false);                    // _TC line 69
    expect_encoding(Format::depth24_stencil8, M_Z24S8, M_Z24S8, false, false);      // _TC line 228
    expect_encoding(Format::b5g6r5_unorm, M_RGB565, M_RGB565, true, false);         // line 111 WXYZ
    expect_encoding(Format::bgr5a1_unorm, M_5551, M_5551, true, false);             // line 114 WXYZ
    expect_encoding(Format::gbgr422, M_YUYV, M_RB_ABSENT, false, false);            // _T_ line 381
    expect_encoding(Format::bgrg422, M_UYVY, M_RB_ABSENT, false, false);            // _T_ line 377
    expect_encoding(Format::astc_4x4_srgb, M_ASTC_4x4, M_RB_ABSENT, false, false);
    expect_encoding(Format::etc2_rgb8, M_ETC2_RGB8, M_RB_ABSENT, false, false);
    expect_encoding(Format::bc1_rgba, M_DXT1, M_RB_ABSENT, false, false);
    expect_encoding(Format::bc7_rgbaunorm, M_BPTC, M_RB_ABSENT, false, false);
    expect_encoding(Format::bc4_runorm, M_RGTC1_FAST, M_RB_ABSENT, false, false);

    // Behavior grounded in the Mesa property computation:
    //  - tu_format_linear_filtering_supported: "!vk_format_is_int(...)".
    //  - COLOR_ATTACHMENT_BLEND is set only for non-integer rows with an rb
    //    field in the color table; compressed rows are _T_ (no rb field).
    for (const auto& row : format_table) {
        const FormatCaps* c = caps(row.format);
        CHECK(c != nullptr);
        if (!c) continue;
        if (row.bytes % 3 == 0) {  // Mesa: non-power-of-two 3-channel rows are texel buffers only
            CHECK(c->sample == Path::none);
            CHECK(c->filter == Path::none);
            CHECK(c->store == Path::none);
            CHECK(c->render == Path::none);
            CHECK(c->blend == Path::none);
            CHECK(c->blit == Path::none);
            continue;
        }
        CHECK(c->sample == Path::native);  // SP encoding exists in the texture table
        CHECK(c->filter == (row.integer() ? Path::none : Path::native));
        const bool blendable = !row.integer() && !row.blocked() &&
                               (c->aspects & uint8_t(AspectMask::color)) != 0;
        CHECK(c->blend == (blendable ? Path::native : Path::none));
        // The RB fast path exists only when the color table gives the row an
        // rb field: blocked rows (all compressed rows and both 4:2:2 rows)
        // are _T_ there, so store and render have no native path.
        const bool has_image = !row.blocked();
        CHECK(c->store == (has_image ? Path::native : Path::none));
        const bool renderable = has_image &&
            (c->aspects & (uint8_t(AspectMask::color) | uint8_t(AspectMask::depth))) != 0;
        CHECK(c->render == (renderable ? Path::native : Path::none));
    }

    // Blocked rows route through the retained-shadow staging path, never a
    // native store/render/blend fast path that the hardware does not have.
    for (Format f : {Format::astc_4x4_srgb, Format::astc_4x4_ldr, Format::astc_4x4_hdr,
                     Format::astc_12x12_srgb, Format::etc2_rgb8, Format::bc1_rgba,
                     Format::bc3_rgba_srgb, Format::bc7_rgbaunorm, Format::bc4_runorm,
                     Format::gbgr422, Format::bgrg422}) {
        const FormatCaps* c = caps(f);
        CHECK(c != nullptr);
        if (!c) continue;
        CHECK(c->rb == 0xffff);
        CHECK(c->store == Path::none);
        CHECK(c->render == Path::none);
        CHECK(c->blend == Path::none);
        CHECK(c->blit == Path::staged);
        CHECK(c->sample == Path::native);   // SAMPLED_IMAGE from the texture table
        CHECK(c->filter == Path::native);   // non-integer: linear filtering supported
    }

    // Aspects. D32 carries depth only; the packed rows carry both; the
    // stencil-only rows carry stencil only.
    CHECK(caps(Format::depth32_float)->aspects == uint8_t(AspectMask::depth));
    CHECK(caps(Format::depth16_unorm)->aspects == uint8_t(AspectMask::depth));
    CHECK(caps(Format::depth24_stencil8)->aspects ==
          (uint8_t(AspectMask::depth) | uint8_t(AspectMask::stencil)));
    CHECK(caps(Format::depth32_stencil8)->aspects ==
          (uint8_t(AspectMask::depth) | uint8_t(AspectMask::stencil)));
    CHECK(caps(Format::stencil8)->aspects == uint8_t(AspectMask::stencil));
    CHECK(caps(Format::x32_stencil8)->aspects == uint8_t(AspectMask::stencil));
    CHECK(caps(Format::x24_stencil8)->aspects == uint8_t(AspectMask::stencil));
    CHECK(caps(Format::rgba8_unorm)->aspects == uint8_t(AspectMask::color));

    // R32Uint: no linear filtering and no blending (integer).
    const FormatCaps* r32u = caps(Format::r32_uint);
    CHECK(r32u->filter == Path::none);
    CHECK(r32u->blend == Path::none);
    CHECK(r32u->integer == true);
    CHECK(r32u->srgb == false);

    // project(): two R16 projections on one row, plane/aspect validation,
    // depth/stencil split and packed component widths (§12 deltas).
    const uint8_t color = uint8_t(AspectMask::color);
    const uint8_t depth = uint8_t(AspectMask::depth);
    const uint8_t stencil = uint8_t(AspectMask::stencil);
    const FormatCaps* r16 = caps(Format::r16_unorm);
    const Projection p010Facts = facts(Format::r16_unorm, 10, 6, 0, 0, 1,
                                       uint8_t(Numeric::Unorm), uint8_t(Swizzle::red),
                                       uint8_t(Swizzle::green), uint8_t(Swizzle::blue),
                                       uint8_t(Swizzle::alpha));
    const Projection p012Facts = facts(Format::r16_unorm, 12, 4, 0, 0, 1,
                                       uint8_t(Numeric::Unorm), uint8_t(Swizzle::red),
                                       uint8_t(Swizzle::green), uint8_t(Swizzle::blue),
                                       uint8_t(Swizzle::alpha));
    // P010 (10 bits shifted 6) and P012 (12 bits shifted 4) share the R16 row.
    auto p010 = project(PlaneKey{uint32_t('P010'), 0, color}, *r16, p010Facts);
    CHECK(p010.has_value() && same(*p010, p010Facts));
    auto p012 = project(PlaneKey{uint32_t('P012'), 0, color}, *r16, p012Facts);
    CHECK(p012.has_value() && same(*p012, p012Facts));
    // 12 bits shifted 6 does not fit a 16-bit container.
    CHECK(!project(PlaneKey{uint32_t('P010'), 0, color}, *r16,
                   facts(Format::r16_unorm, 12, 6, 0, 0, 1, uint8_t(Numeric::Unorm),
                         uint8_t(Swizzle::red), uint8_t(Swizzle::green),
                         uint8_t(Swizzle::blue), uint8_t(Swizzle::alpha))).has_value());
    // Same row, two surface codes, wrong plane and wrong aspect.
    CHECK(!project(PlaneKey{uint32_t('P010'), 2, color}, *r16, p010Facts).has_value());
    CHECK(!project(PlaneKey{uint32_t('P012'), 2, color}, *r16, p012Facts).has_value());
    CHECK(!project(PlaneKey{uint32_t('P010'), 0, depth}, *r16, p010Facts).has_value());
    CHECK(!project(PlaneKey{uint32_t('P010'), 0, 0}, *r16, p010Facts).has_value());
    CHECK(!project(PlaneKey{uint32_t('P010'), 0, 3}, *r16, p010Facts).has_value());  // one aspect per key
    CHECK(!project(PlaneKey{0, 1, color}, *r16, p010Facts).has_value());             // single-plane code

    // Subsampled RG chroma with both shifts 1.
    const Projection chromaFacts = facts(Format::rg16_unorm, 10, 6, 1, 1, 2,
                                         uint8_t(Numeric::Unorm), uint8_t(Swizzle::red),
                                         uint8_t(Swizzle::green), uint8_t(Swizzle::zero),
                                         uint8_t(Swizzle::one));
    auto chroma = project(PlaneKey{uint32_t('P010'), 1, color}, *caps(Format::rg16_unorm),
                          chromaFacts);
    CHECK(chroma.has_value() && same(*chroma, chromaFacts));
    CHECK(chroma->xShift == 1 && chroma->yShift == 1);
    const Projection nvChroma = facts(Format::rg8_unorm, 8, 0, 1, 1, 2,
                                      uint8_t(Numeric::Unorm), uint8_t(Swizzle::red),
                                      uint8_t(Swizzle::green), uint8_t(Swizzle::zero),
                                      uint8_t(Swizzle::one));
    auto nvc = project(PlaneKey{uint32_t('NV12'), 1, color}, *caps(Format::rg8_unorm),
                       nvChroma);
    CHECK(nvc.has_value() && nvc->xShift == 1 && nvc->yShift == 1);

    // 17x9 luma gives 9x5 chroma through CX2's plane encoding.
    PlaneEncoding chromaPlane = plane_encoding(uint32_t('P010'), 1);
    CHECK(chromaPlane.valid_bits == 10 && chromaPlane.lsb == 6);
    CHECK(chromaPlane.x_shift == 1 && chromaPlane.y_shift == 1);
    CHECK(chromaPlane.width(17) == 9 && chromaPlane.height(9) == 5);
    CHECK(chromaPlane.width(17) == chroma_ceil(17) && chromaPlane.height(9) == chroma_ceil(9));
    PlaneEncoding lumaPlane = plane_encoding(uint32_t('P010'), 0);
    CHECK(lumaPlane.x_shift == 0 && lumaPlane.y_shift == 0);
    CHECK(lumaPlane.width(17) == 17 && lumaPlane.height(9) == 9);
    PlaneEncoding nv12Chroma = plane_encoding(uint32_t('NV12'), 1);
    CHECK(nv12Chroma.valid_bits == 8 && nv12Chroma.lsb == 0 &&
          nv12Chroma.x_shift == 1 && nv12Chroma.y_shift == 1);

    // Distinguish the D24 and S8 aspect projections on the packed row.
    const Projection d24Facts = facts(Format::depth24_stencil8, 24, 0, 0, 0, 1,
                                      uint8_t(Numeric::Depth), uint8_t(Swizzle::red),
                                      uint8_t(Swizzle::one), uint8_t(Swizzle::zero),
                                      uint8_t(Swizzle::zero));
    const Projection s8Facts = facts(Format::stencil8, 8, 0, 0, 0, 1,
                                     uint8_t(Numeric::Stencil), uint8_t(Swizzle::red),
                                     uint8_t(Swizzle::one), uint8_t(Swizzle::zero),
                                     uint8_t(Swizzle::zero));
    const Projection d32Facts = facts(Format::depth32_float, 32, 0, 0, 0, 1,
                                      uint8_t(Numeric::Depth), uint8_t(Swizzle::red),
                                      uint8_t(Swizzle::one), uint8_t(Swizzle::zero),
                                      uint8_t(Swizzle::zero));
    auto dp = project(PlaneKey{0, 0, depth}, *caps(Format::depth24_stencil8), d24Facts);
    CHECK(dp.has_value() && dp->bits == 24 && dp->physical == Format::depth24_stencil8);
    auto sp = project(PlaneKey{0, 0, stencil}, *caps(Format::depth24_stencil8), s8Facts);
    CHECK(sp.has_value() && sp->bits == 8 && sp->physical == Format::stencil8);
    CHECK(dp->physical != sp->physical && dp->numeric != sp->numeric);
    CHECK(project(PlaneKey{0, 0, depth}, *caps(Format::depth32_stencil8), d32Facts).has_value());
    CHECK(project(PlaneKey{0, 0, stencil}, *caps(Format::depth32_stencil8), s8Facts).has_value());
    // Stencil-only rows reject the depth aspect; D32 rejects the stencil aspect.
    CHECK(!project(PlaneKey{0, 0, depth}, *caps(Format::stencil8), d24Facts).has_value());
    CHECK(!project(PlaneKey{0, 0, stencil}, *caps(Format::depth32_float), s8Facts).has_value());
    CHECK(!project(PlaneKey{0, 0, depth}, *caps(Format::x24_stencil8), d24Facts).has_value());
    CHECK(!project(PlaneKey{0, 0, depth}, *caps(Format::x32_stencil8), d32Facts).has_value());
    CHECK(project(PlaneKey{0, 0, stencil}, *caps(Format::x24_stencil8), s8Facts).has_value());
    CHECK(project(PlaneKey{0, 0, stencil}, *caps(Format::x32_stencil8), s8Facts).has_value());

    // Packed component widths: the per-component container is the block's
    // total bits, which is not the bytes-per-block count.
    const FormatCaps* rgb10a2 = caps(Format::rgb10a2_unorm);
    CHECK(rgb10a2->bytes == 4);       // bytes/block
    CHECK((rgb10a2->viewClass & 0x1f) == 4);
    CHECK(((rgb10a2->viewClass >> 5) & 0x7) == 4);  // channels, distinct from bytes
    CHECK((rgb10a2->copyClass & 0x1f) == 4);
    CHECK(((rgb10a2->copyClass >> 8) & 0xf) == 1);  // block width
    CHECK(((rgb10a2->copyClass >> 12) & 0xf) == 1); // block height
    CHECK(project(PlaneKey{0, 0, color}, *rgb10a2,
                  facts(Format::rgb10a2_unorm, 10, 0, 0, 0, 4, uint8_t(Numeric::Unorm),
                        uint8_t(Swizzle::red), uint8_t(Swizzle::green),
                        uint8_t(Swizzle::blue), uint8_t(Swizzle::alpha))).has_value());
    // Alpha occupies the top two bits of the same 32-bit container.
    CHECK(project(PlaneKey{0, 0, color}, *rgb10a2,
                  facts(Format::rgb10a2_unorm, 2, 30, 0, 0, 4, uint8_t(Numeric::Unorm),
                        uint8_t(Swizzle::red), uint8_t(Swizzle::green),
                        uint8_t(Swizzle::blue), uint8_t(Swizzle::alpha))).has_value());
    CHECK(!project(PlaneKey{0, 0, color}, *rgb10a2,
                   facts(Format::rgb10a2_unorm, 33, 0, 0, 0, 4, uint8_t(Numeric::Unorm),
                         uint8_t(Swizzle::red), uint8_t(Swizzle::green),
                         uint8_t(Swizzle::blue), uint8_t(Swizzle::alpha))).has_value());
    // Unequal packed channel widths against fixed expected values: the
    // projection retains exactly the facts the caller supplied.
    auto retained = project(PlaneKey{0, 0, color}, *caps(Format::bgr10_xr),
                            facts(Format::bgr10_xr, 10, 0, 0, 0, 3, uint8_t(Numeric::XR),
                                  uint8_t(Swizzle::blue), uint8_t(Swizzle::green),
                                  uint8_t(Swizzle::red), uint8_t(Swizzle::alpha)));
    CHECK(retained.has_value() && same(*retained,
          facts(Format::bgr10_xr, 10, 0, 0, 0, 3, uint8_t(Numeric::XR),
                uint8_t(Swizzle::blue), uint8_t(Swizzle::green),
                uint8_t(Swizzle::red), uint8_t(Swizzle::alpha))));
    CHECK(retained->channels == 3);   // three data lanes; alpha width differs
    // A blocked plane bound is the block's total bits (128), not a 32-bit
    // component container.
    CHECK(project(PlaneKey{0, 0, color}, *caps(Format::astc_4x4_srgb),
                  facts(Format::astc_4x4_srgb, 64, 64, 0, 0, 4, uint8_t(Numeric::Srgb),
                        uint8_t(Swizzle::red), uint8_t(Swizzle::green),
                        uint8_t(Swizzle::blue), uint8_t(Swizzle::alpha))).has_value());
    CHECK(!project(PlaneKey{0, 0, color}, *caps(Format::astc_4x4_srgb),
                   facts(Format::astc_4x4_srgb, 65, 64, 0, 0, 4, uint8_t(Numeric::Srgb),
                         uint8_t(Swizzle::red), uint8_t(Swizzle::green),
                         uint8_t(Swizzle::blue), uint8_t(Swizzle::alpha))).has_value());

    // Swapped chroma order against fixed expected values: the projection
    // keeps the component order the caller supplied from the canonical
    // surface mapping, and the two 4:2:2 rows differ only by that order.
    const Projection yuyvFacts = facts(Format::gbgr422, 8, 0, 1, 0, 3,
                                       uint8_t(Numeric::Unorm), uint8_t(Swizzle::green),
                                       uint8_t(Swizzle::blue), uint8_t(Swizzle::green),
                                       uint8_t(Swizzle::red));
    auto yuyv = project(PlaneKey{0, 0, color}, *caps(Format::gbgr422), yuyvFacts);
    CHECK(yuyv.has_value() && same(*yuyv, yuyvFacts));
    const Projection uyvyFacts = facts(Format::bgrg422, 8, 0, 1, 0, 3,
                                       uint8_t(Numeric::Unorm), uint8_t(Swizzle::blue),
                                       uint8_t(Swizzle::green), uint8_t(Swizzle::red),
                                       uint8_t(Swizzle::green));
    auto uyvy = project(PlaneKey{0, 0, color}, *caps(Format::bgrg422), uyvyFacts);
    CHECK(uyvy.has_value() && same(*uyvy, uyvyFacts));
    CHECK(yuyv->map[1] == uint8_t(Swizzle::blue) && uyvy->map[1] == uint8_t(Swizzle::green));

    // Fact validation bounds.
    const FormatCaps* rgba = caps(Format::rgba8_unorm);
    CHECK(!project(PlaneKey{0, 0, color}, *rgba,
                   facts(Format::rgba8_unorm, 8, 0, 0, 0, 0, uint8_t(Numeric::Unorm), 0, 1, 2, 3)).has_value());
    CHECK(!project(PlaneKey{0, 0, color}, *rgba,
                   facts(Format::rgba8_unorm, 8, 0, 0, 0, 5, uint8_t(Numeric::Unorm), 0, 1, 2, 3)).has_value());
    CHECK(!project(PlaneKey{0, 0, color}, *rgba,
                   facts(Format::rgba8_unorm, 8, 0, 0, 0, 4, 9, 0, 1, 2, 3)).has_value());
    Projection badMap = facts(Format::rgba8_unorm, 8, 0, 0, 0, 4, uint8_t(Numeric::Unorm), 0, 1, 2, 3);
    badMap.map[3] = 6;
    CHECK(!project(PlaneKey{0, 0, color}, *rgba, badMap).has_value());
    CHECK(!project(PlaneKey{uint32_t('NV12'), 3, color}, *caps(Format::rg8_unorm),
                   nvChroma).has_value());

    std::printf("verify: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
