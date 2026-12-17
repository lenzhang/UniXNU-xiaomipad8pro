/* SPDX-License-Identifier: MIT */
// Real QuartzCore rounded-shape specializations through the shipping graphics compiler.
// PIANO_REAL_QUARTZCORE_METALLIB names the target's default.metallib (Apple bytes stay outside the tree).
#include "gfx/DirectGraphicsPipeline.hpp"
#include "gfx/air.h"
#include "AirInput.hpp"
#include "freedreno/isa/ir3-isa.h"
#include "compiler/shader_enums.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <vector>

using namespace piano::a830;
using namespace piano::a830::gfx;

extern "C" bool piano_render_gfx_specialize(
    const piano_direct_function_constant*, size_t, const piano_direct_function_constant*, size_t,
    const piano_direct_linked_function*, size_t, const piano_direct_linked_function*, size_t);
extern "C" void piano_render_gfx_clear_specialization();

namespace {

std::span<const uint8_t> air_slice(std::vector<uint8_t>& bytes)
{
    if (bytes.size() < 8 || __builtin_bswap32(*reinterpret_cast<const uint32_t*>(bytes.data())) != 0xcafebabe)
        return bytes;
    auto word = [&](size_t at) { return __builtin_bswap32(*reinterpret_cast<const uint32_t*>(bytes.data() + at)); };
    const uint32_t count = word(4);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t at = 8 + i * 20;
        if (word(at) != 0x01000017) continue;
        const uint32_t offset = word(at + 8), size = word(at + 12);
        if (offset > bytes.size() || size > bytes.size() - offset)
            throw std::runtime_error("invalid QuartzCore AIR slice");
        return std::span(bytes).subspan(offset, size);
    }
    throw std::runtime_error("QuartzCore has no AIR slice");
}

std::string disassemble(const ProgramInfo& info)
{
    char* raw = nullptr;
    size_t bytes = 0;
    FILE* stream = open_memstream(&raw, &bytes);
    if (!stream) throw std::runtime_error("open_memstream failed");
    isa_decode_options options{};
    options.gpu_id = 830;
    options.show_errors = true;
    ir3_isa_disasm(const_cast<uint32_t*>(info.binary.data()), int(info.instruction_units * 128), stream, &options);
    fclose(stream);
    std::unique_ptr<char, decltype(&std::free)> owner(raw, std::free);
    if (!raw || !bytes) throw std::runtime_error("empty ir3 disassembly");
    return std::string(raw, bytes);
}

struct Recipe {
    std::vector<FunctionConstant> vertex;
    std::vector<FunctionConstant> fragment;
};

Recipe shape_recipe(uint8_t image_function)
{
    static std::byte no = std::byte{0}, yes = std::byte{1}, zero = std::byte{0}, one = std::byte{1};
    static std::byte three = std::byte{3}, blend = std::byte{63}, shape = std::byte{0};
    shape = std::byte{image_function};
    auto boolean = [&](uint32_t index, bool value, std::string_view name) {
        const std::byte& selected = value ? yes : no;
        return FunctionConstant{index, 53, std::span<const std::byte>(&selected, 1), name};
    };
    auto uchar = [&](uint32_t index, const std::byte& value, std::string_view name) {
        return FunctionConstant{index, 49, std::span<const std::byte>(&value, 1), name};
    };
    Recipe r;
    r.vertex = {
        boolean(0, false, "fc_generic"), boolean(46, false, "fc_perspective"),
        uchar(3, zero, "fc_vertex_layout"), uchar(53, one, "fc_texcoord_count0"),
        uchar(54, zero, "fc_texcoord_count1"),
    };
    r.fragment = {
        boolean(0, false, "fc_generic"), boolean(4, true, "fc_framebuffer_fetch"),
        uchar(5, three, "fc_attachment_count"), boolean(7, false, "fc_has_lod_bias"),
        boolean(8, false, "fc_has_noise_scale"), boolean(9, false, "fc_has_ycbcr_matrix"),
        boolean(10, false, "fc_has_gamma_luts"), boolean(11, false, "fc_has_asg_77_weights"),
        boolean(12, false, "fc_has_attachment_0"), boolean(13, false, "fc_has_attachment_1"),
        boolean(14, false, "fc_has_attachment_2"), boolean(15, false, "fc_has_image_0A"),
        boolean(16, false, "fc_has_image_1A"), boolean(17, false, "fc_has_image_0B"),
        boolean(18, false, "fc_has_image_1B"), boolean(19, false, "fc_has_image_0C"),
        boolean(20, false, "fc_has_image_1C"), boolean(21, false, "fc_has_noise_tex"),
        boolean(23, false, "fc_has_color_params"), boolean(24, false, "fc_has_color_trc0"),
        boolean(25, false, "fc_has_color_trc1"), boolean(26, false, "fc_has_color_cube0"),
        boolean(27, false, "fc_has_color_cube1"), uchar(28, three, "fc_texture_function"),
        uchar(29, blend, "fc_blend_function"), uchar(32, one, "fc_image_count"),
        uchar(47, shape, "fc_image_function0"), boolean(46, false, "fc_perspective"),
        uchar(3, zero, "fc_vertex_layout"), uchar(53, one, "fc_texcoord_count0"),
        uchar(54, zero, "fc_texcoord_count1"),
    };
    // Core Animation supplies every optional constant too. Match that contract rather than
    // testing the translator's recovery value for an intentionally artificial undefined case.
    r.fragment.insert(r.fragment.end(), {
        boolean(37, false, "fc_clamp_color"), boolean(38, false, "fc_extended_range"),
        boolean(39, false, "fc_unbounded_range"), boolean(40, false, "fc_debug_xr"),
        boolean(41, false, "fc_has_premultiply"), boolean(42, false, "fc_has_hdr_scale"),
        boolean(43, false, "fc_has_edr_factor"), boolean(22, false, "fc_has_lut_tex"),
        uchar(57, zero, "fc_color_inputs0"), uchar(58, zero, "fc_color_inputs1"),
        boolean(63, false, "fc_color_opaque0"), boolean(64, false, "fc_color_opaque1"),
        boolean(65, false, "fc_color_match_skip_premultiply0"),
        boolean(66, false, "fc_color_match_skip_premultiply1"),
        uchar(34, zero, "fc_dest_index"), uchar(35, zero, "fc_dest_count"),
        uchar(31, zero, "fc_destination_function"), uchar(36, zero, "fc_noise_width"),
        uchar(48, zero, "fc_image_function1"), uchar(49, zero, "fc_coord_function0"),
        uchar(50, zero, "fc_coord_function1"), uchar(51, zero, "fc_plane_count0"),
        uchar(52, zero, "fc_plane_count1"), uchar(55, zero, "fc_memoryless_index0"),
        uchar(56, zero, "fc_memoryless_index1"), uchar(67, zero, "fc_filter0"),
        uchar(68, zero, "fc_filter1"),
    });
    static const std::array<std::byte, 4> opcodes{};
    r.fragment.insert(r.fragment.end(), {
        FunctionConstant{59, 52, std::span<const std::byte>(opcodes), "fc_color_opcodes0"},
        FunctionConstant{60, 52, std::span<const std::byte>(opcodes), "fc_color_opcodes1"},
        FunctionConstant{61, 50, std::span<const std::byte>(opcodes).first<2>(), "fc_color_opcodes_ext0"},
        FunctionConstant{62, 50, std::span<const std::byte>(opcodes).first<2>(), "fc_color_opcodes_ext1"},
    });
    return r;
}

const char* interpolation_name(Interpolation value)
{
    switch (value) {
    case Interpolation::flat: return "flat";
    case Interpolation::no_perspective: return "noperspective";
    default: return "perspective";
    }
}

std::string varying_map(const std::vector<Varying>& varyings)
{
    std::string result;
    for (const auto& varying : varyings) {
        if (varying.slot < VARYING_SLOT_VAR0)
            continue;
        char row[128];
        std::snprintf(row, sizeof(row), " user%u@loc%u/mask0x%x/reg%u/%s",
                      varying.slot - VARYING_SLOT_VAR0, varying.location, varying.components,
                      varying.regid, interpolation_name(varying.interpolation));
        result += row;
    }
    return result.empty() ? " none" : result;
}

bool linkage_ok(const Linkage& link, std::string& error)
{
    bool any = false;
    for (const auto& input : link.inputs) {
        if (input.slot < VARYING_SLOT_VAR0)
            continue;
        any = true;
        const auto output = std::ranges::find_if(link.outputs, [&](const Varying& candidate) {
            return candidate.slot == input.slot;
        });
        if (output == link.outputs.end()) {
            error = "FS user" + std::to_string(input.slot - VARYING_SLOT_VAR0) + " has no VS output";
            return false;
        }
        if (output->interpolation != input.interpolation) {
            error = "interpolation mismatch at user" + std::to_string(input.slot - VARYING_SLOT_VAR0);
            return false;
        }
        for (unsigned component = 0; component < 4; ++component) {
            if (!(input.components & (1u << component)))
                continue;
            const unsigned location = input.location + component;
            if (location < output->location || location >= output->location + 4 ||
                !(output->components & (1u << (location - output->location)))) {
                error = "FS user" + std::to_string(input.slot - VARYING_SLOT_VAR0) +
                        " component " + std::to_string(component) + " reads unwritten VPC location " +
                        std::to_string(location);
                return false;
            }
        }
    }
    if (!any) {
        error = "shape pair has no user FS input";
        return false;
    }
    return true;
}

void require_linkage(const DirectGraphicsPipeline& pipeline, unsigned shape)
{
    const auto& link = pipeline.linkage(Pass::Rendering);
    std::cout << "link shape=" << shape << " VS" << varying_map(link.outputs)
              << " FS" << varying_map(link.inputs) << '\n';
    std::string error;
    if (!linkage_ok(link, error))
        throw std::runtime_error("shape linkage: " + error);
    const auto resources = pipeline.resources(Program::RenderingVertex);
    if (std::ranges::none_of(resources, [](const gfx_air_resource& resource) {
        return resource.kind == GFX_BUFFER && resource.buffer == 3;
    }))
        throw std::runtime_error("shape vertex stage does not declare texture-matrix buffer 3");

    Linkage mutated = link;
    const auto input = std::ranges::find_if(mutated.inputs, [](const Varying& candidate) {
        return candidate.slot >= VARYING_SLOT_VAR0;
    });
    ++input->location;
    if (linkage_ok(mutated, error))
        throw std::runtime_error("one-component FS input mutation escaped the linkage guard");
}

} // namespace

int main()
{
    const char* path = std::getenv("PIANO_REAL_QUARTZCORE_METALLIB");
    if (!path) {
        std::puts("SKIP graphics-corner-ir3: PIANO_REAL_QUARTZCORE_METALLIB is not set");
        return 0;
    }
    try {
        std::ifstream file(path, std::ios::binary);
        std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(file), {}};
        if (bytes.empty()) throw std::runtime_error("empty QuartzCore metallib");
        const auto library = air_slice(bytes);
        std::string assembly[2];
        for (unsigned i = 0; i < 2; ++i) {
            auto recipe = shape_recipe(i ? 11 : 10);
            AirInput vs(std::as_bytes(library), "fixed_vert_lph_spc", recipe.vertex, {});
            AirInput fs(std::as_bytes(library), "fixed_frag_lph_cpf", recipe.fragment, {});
            if (!piano_render_gfx_specialize(vs.values.data(), vs.values.size(), fs.values.data(), fs.values.size(),
                                             nullptr, 0, nullptr, 0))
                throw std::runtime_error("function specialization rejected");
            struct Clear { ~Clear() { piano_render_gfx_clear_specialization(); } } clear;
            auto pipeline = DirectGraphicsPipeline::compile({library, vs.name}, {library, fs.name},
                                                             {.color_formats = {80, 80, 80}});
            require_linkage(pipeline, i ? 11 : 10);
            assembly[i] = disassemble(pipeline.program(Program::Fragment));
            if (std::getenv("PIANO_CORNER_DUMP")) {
                const auto info = pipeline.program(Program::Fragment);
                std::cerr << "shape=" << (i ? 11 : 10) << " units=" << info.instruction_units
                          << " mrt_mask=" << std::hex << info.mrt_mask << std::dec << " discard=" << info.discard << '\n';
                std::cerr << assembly[i] << '\n';
            }
            if (assembly[i].find("sqrt") == std::string::npos && assembly[i].find("rsq") == std::string::npos)
                throw std::runtime_error(i ? "superellipse lost its norm instruction" : "circle lost its norm instruction");
            if (assembly[i].find("dsx") == std::string::npos || assembly[i].find("dsy") == std::string::npos)
                throw std::runtime_error("analytic antialias lost its A830 derivative instructions");
        }
        if (assembly[0] == assembly[1])
            throw std::runtime_error("circle and superellipse produced identical ir3");
        std::puts("PASS graphics-corner-ir3: linked CA circle/superellipse pairs retain analytic norms and dsx/dsy");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL graphics-corner-ir3: %s\n", error.what());
        return 1;
    }
}
