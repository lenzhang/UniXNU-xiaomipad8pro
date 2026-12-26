// SPDX-License-Identifier: MIT
// CPU only. Link DirectTextureDescriptors.cpp, DirectRopStatePm4.cpp and the AdrenoPM4 kit.
#include "../render/DirectAttachment.hpp"
#include "../rop/DirectClear.hpp"
#include <cassert>
#include <cstdio>

using namespace piano::a830;
using namespace piano::a830::render;
using F = tex::Format;
using P = rop::PixelFormat;
using L = tiler::LoadAction;
using S = tiler::StoreAction;

static constexpr auto packed = P::Depth24Unorm_Stencil8;

static RenderPass make_pass(unsigned n, unsigned aspects, L z, L s, S store_z, S store_s)
{
    RenderPass p{.width = 1, .height = 1, .samples = n};
    if (aspects & 1)
        p.depth = Attachment{.format = packed, .load = z, .store = store_z, .clear = {0x00345678}};
    if (aspects & 2)
        p.stencil = Attachment{.format = packed, .load = s, .store = store_s, .clear = {0xa9000000}};
    return p;
}

static unsigned actions(unsigned n)
{
    unsigned cases = 0;
    for (unsigned aspects : {1, 2, 3})
    for (L z : {L::DontCare, L::Load, L::Clear})
    for (L s : {L::DontCare, L::Load, L::Clear})
    for (unsigned a = 0; a < (n == 1 ? 2u : 4u); ++a)
    for (unsigned b = 0; b < (n == 1 ? 2u : 4u); ++b) {
        if ((!(aspects & 1) && (a || z != L::DontCare)) ||
            (!(aspects & 2) && (b || s != L::DontCare)))
            continue;
        // The two-destination case needs engine buffers. This fixture has
        // only the descriptors, and exercises either individual destination.
        if (a & b & 2) continue;
        auto p = make_pass(n, aspects, z, s, S(a), S(b));
        if (p.depth) p.depth->resolve.storage.offset = 4096;
        if (p.stencil) p.stencil->resolve.storage.offset = 8192;
        merge_packed_actions(p);
        assert(p.depth && !p.stencil);
        const auto& d = *p.depth;
        assert(d.packed_aspects == aspects);
        assert(d.store == S(a | b));
        assert(d.store_mask == ((a & 1) | ((b & 1) << 1)));
        assert(d.resolve_mask == ((a >> 1) | (b & 2)));
        if (d.resolve_mask)
            assert(d.resolve.storage.offset == (d.resolve_mask == 1 ? 4096 : 8192));
        assert(d.load == std::max(z, s));
        if (d.load == L::Clear) {
            assert(d.clear_mask == (unsigned(z == L::Clear) | (unsigned(s == L::Clear) << 1)));
            if (z == L::Clear) assert((d.clear[0] & 0xffffff) == 0x345678);
            if (s == L::Clear) assert((d.clear[0] >> 24) == 0xa9);
        }
        ++cases;
    }
    for (uint8_t mask : {1, 2, 3}) {
        auto p = make_pass(n, 3, L::Clear, mask & 2 ? L::Clear : L::Load, S::Store, S::Store);
        p.depth->clear_mask = mask;
        p.depth->clear[0] = rop::depth_clear(F::depth24_stencil8, .5, 0xe3);
        p.stencil->clear[0] = 0;
        merge_packed_actions(p);
        assert(p.depth->clear_mask == mask && p.depth->clear[0] == 0xe37fffff);
        ++cases;
    }
    return cases;
}

static rop::RopRegisters registers(rop::RopState state)
{
    rop::RopRegisters regs{};
    const auto words = rop::emit_rop_state(state);
    assert(rop::decode_rop_stream(words, regs));
    assert((1u << unsigned(regs.samples)) == unsigned(state.rasterizer.sample_count));
    return regs;
}

static void test_planes(unsigned n)
{
    for (unsigned aspects : {1, 2, 3}) {
        auto pass = make_pass(n, aspects, L::Load, L::Load, S::Store, S::Store);
        merge_packed_actions(pass);
        rop::RopState state{};
        state.depth_stencil_format = packed;
        state.rasterizer.sample_count = rop::SampleCount(n);
        auto& ds = state.depth_stencil;
        ds.depth_compare_function = aspects == 2 ? rop::CompareFunction::Never : rop::CompareFunction::Less;
        ds.has_front_face_stencil = ds.has_back_face_stencil = true;
        ds.front_face_stencil.stencil_compare = aspects == 1 ? rop::CompareFunction::Never : rop::CompareFunction::Always;
        ds.front_face_stencil.depth_stencil_pass_operation = rop::StencilOperation::IncrementClamp;
        ds.back_face_stencil = ds.front_face_stencil;
        mask_packed_tests(ds, pass.depth->packed_aspects);
        const auto regs = registers(state);
        for (unsigned i = 0; i < n; ++i) {
            const rop::SimPixel pixel{.depth = .75f, .stencil = uint8_t(31 + i)};
            const float depth = float(1 + i) / 16;
            auto result = rop::simulate_rop_pixel(regs, {.depth_stencil_format = packed}, 0,
                {.position = {0, 0, depth}, .sample = i, .front_facing = (i % 2 == 0)}, pixel);
            assert(result.sample_enabled && result.depth_test && result.stencil_test);
            assert(result.depth_written == bool(aspects & 1));
            assert(result.pixel.depth == (aspects & 1 ? depth : pixel.depth));
            assert(result.pixel.stencil == pixel.stencil + bool(aspects & 2));
        }
    }
}

// U9 residual. A second draw of the same geometry is slightly above its
// rounded D16 store. With the widened comparison it can fail on reload.
static void reload(unsigned n)
{
    constexpr float z = 0.250005f;
    for (auto compare : {rop::CompareFunction::Equal, rop::CompareFunction::LessEqual}) {
        rop::RopState state{};
        state.rasterizer.sample_count = rop::SampleCount(n);
        state.rasterizer.depth_bias_enabled = true;
        state.rasterizer.depth_bias = 1.f;
        state.depth_stencil.depth_compare_function = compare;
        state.depth_stencil_format = P::Depth16Unorm;
        auto narrow = registers(state);
        state.depth_stencil_format = P::Depth32Float_Stencil8;
        auto wide = registers(state);
        assert(narrow.offset_offset == 1.f && wide.offset_offset == 1.f);
        // The simulator does not apply triangle bias. Compare unbiased depth.
        const rop::SimPixel stored{.depth = std::round(z * 65535.f) / 65535.f};
        assert(stored.depth < z);
        const rop::SimFragment draw{.position = {0, 0, z}, .sample = n - 1};
        assert(rop::simulate_rop_pixel(narrow, {.depth_stencil_format = P::Depth16Unorm}, 0, draw, stored).depth_test);
        assert(!rop::simulate_rop_pixel(wide, {.depth_stencil_format = P::Depth32Float_Stencil8}, 0, draw, stored).depth_test);
    }
}

int main()
{
    unsigned count = 0;
    for (unsigned n : {1, 2, 4, 8}) {
        count += actions(n);
        test_planes(n);
        reload(n);
    }
    std::printf("depthplus: %u packed actions, 45 ROP samples, 8 reload differences\n", count);
}
