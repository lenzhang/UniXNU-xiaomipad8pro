/* SPDX-License-Identifier: MIT */
#include "bvh_layout.hpp"
#include "NBDirectComputeEngine.hpp"
#include "PianoGpuInputs.h"
#include "compiler.h"
#include "pm4.hpp"
#include "texture_fixture.hpp"
#include "transport.hpp"

#include "compiler/spirv/spirv.h"
#include "freedreno/isa/ir3-isa.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace piano::a830;
using namespace piano::a830::rt;

#define REQUIRE(expression) do { if (!(expression)) throw std::runtime_error(#expression); } while (0)

static_assert(sizeof(detail::RootTable::Entry) == PIANO_ROOT_ENTRY_BYTES);
static_assert(detail::RootTable::first_resident == PIANO_ROOT_FIRST_SLOT + buffer_slots);

namespace {

constexpr Triangle unit{{Point{0, 0, 0}, Point{1, 0, 0}, Point{0, 1, 0}}, 37, 42};
constexpr Aabb box{{0, 0, 0}, {1, 1, 1}, 17, 13, false};

template<class T>
void write_bytes(std::span<std::byte> bytes, size_t offset, const T& value)
{
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

std::vector<std::byte> load(const char* filename)
{
    std::ifstream file(filename, std::ios::binary | std::ios::ate);
    REQUIRE(file);
    const auto bytes = file.tellg();
    REQUIRE(bytes > 0);
    std::vector<std::byte> result(static_cast<size_t>(bytes));
    file.seekg(0);
    REQUIRE(file.read(reinterpret_cast<char*>(result.data()), bytes));
    return result;
}

template<class Action>
void expect_error(Action act)
{
    bool failed = false;
    try {
        act();
    } catch (const std::exception&) {
        failed = true;
    }
    REQUIRE(failed);
}

void layout_test()
{
    Engine engine(Backend::mock);
    Transform moved = identity;
    moved[0][3] = 2;
    const std::array geometry{Geometry{std::span(&unit, 1)}, Geometry{{}, std::span(&box, 1)}};
    constexpr uint32_t user_id = 0xf1230009;
    const std::array instances{Instance{0, identity, 3, 3}, Instance{1, moved, user_id, 0x80}};
    auto scene = build_scene(engine, geometry, instances);
    const auto& blas = scene.blas[0];
    const auto& aabb = scene.blas[1];
    const auto& tlas = scene.tlas;
    const auto triangle = blas->snapshot();
    const auto bounding_box = aabb->snapshot();
    auto top = tlas->snapshot();

    REQUIRE(blas->gpu_resource_id() > UINT32_MAX && aabb->gpu_resource_id() > UINT32_MAX &&
            tlas->gpu_resource_id() > UINT32_MAX);

    std::array<std::byte, 256> golden{};
    write_bytes(golden, 12, std::array{1.0f, 1.0f, 0.0f});
    write_bytes(golden, 24, blas->gpu_resource_id() + 192);
    write_bytes(golden, 32, uint32_t{1u << 2});
    write_bytes(golden, 36, std::array<uint32_t, 3>{1, 1, 1});
    write_bytes(golden, 48, std::array<uint64_t, 3>{256, 256, 200});
    write_bytes(golden, 80, blas->gpu_resource_id());
    write_bytes(golden, 188, UINT32_MAX);
    write_bytes(golden, 192, uint32_t{37});
    write_bytes(golden, 196, unit.vertices);
    write_bytes(golden, 232, uint32_t{42});
    write_bytes(golden, 252, uint32_t{1u << 25});
    REQUIRE(std::ranges::equal(golden, triangle));

    write_bytes(golden, 20, 1.0f);
    write_bytes(golden, 24, aabb->gpu_resource_id() + 192);
    write_bytes(golden, 32, uint32_t{(1u << 6) | (1u << 3)});
    write_bytes(golden, 80, aabb->gpu_resource_id());
    write_bytes(golden, 192, uint32_t{17});
    write_bytes(golden, 196, std::array{box.min, box.max, Point{}});
    write_bytes(golden, 232, uint32_t{13});
    write_bytes(golden, 252, uint32_t{(1u << 25) | (1u << 26) | (1u << 27)});
    REQUIRE(std::ranges::equal(golden, bounding_box));

    REQUIRE(top.size() == 640);
    const auto header = read_record<tu_accel_struct_header>(top, 0);
    REQUIRE(header.bvh_ptr == tlas->gpu_resource_id() + 448);
    REQUIRE(header.instance_count == 2);
    const auto second = read_record<tu_instance_descriptor>(top, 256);
    REQUIRE(second.bvh_ptr == aabb->gpu_resource_id() + 192 && second.bvh_offset == 192 &&
            second.custom_instance_index == user_id && second.sbt_offset_and_flags == 0);
    REQUIRE(second.otw_matrix.values[0][3] == 2.0f && second.wto_matrix.values[0][3] == -2.0f);
    REQUIRE(read_record<uint32_t>(top, 444) == UINT32_MAX);
    REQUIRE(read_record<uint32_t>(top, 440) == 0 && read_record<uint32_t>(top, 436) == 0);

    // Complete 64-byte A830 box. Child minima round down and maxima round up.
    const std::array<uint8_t, 64> root{
        1, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 65, 129, 0,
        127, 0, 0, 193, 129, 129,
        255, 255, 255, 0, 0, 0, 255, 255, 255, 0, 0, 0,
        255, 255, 255, 0, 0, 0, 255, 255, 255, 0, 0, 0,
        255, 255, 255, 0, 0, 0, 255, 255, 255, 0, 0, 0,
        128, 127, 127, 2, 0, 1,
    };
    REQUIRE(std::ranges::equal(std::span(top).subspan(448, 64), std::as_bytes(std::span(root))));
    const auto leaf = read_record<tu_leaf_node>(top, 576);
    REQUIRE(leaf.id == 1 && leaf.type_flags == ((1u << 24) | (1u << 25)) &&
            std::bit_cast<uint32_t>(leaf.coords[2][0]) == 0x8048);

    bool keep_aabb = true;
    const Resolve resolve = [&](uint64_t address, size_t bytes) -> std::span<const std::byte> {
        if (address == blas->gpu_resource_id() && bytes <= triangle.size())
            return std::span(triangle).first(bytes);
        if (keep_aabb && address == aabb->gpu_resource_id() && bytes <= bounding_box.size())
            return std::span(bounding_box).first(bytes);
        return {};
    };
    REQUIRE(validate_bvh(top, tlas->gpu_resource_id(), PIANO_RT_TLAS, resolve));
    auto padded = top;
    padded.resize(top.size() + 256, std::byte{0xcd});
    REQUIRE(validate_bvh(padded, tlas->gpu_resource_id(), PIANO_RT_TLAS, resolve));
    padded.resize(top.size() - 1);
    REQUIRE(!validate_bvh(padded, tlas->gpu_resource_id(), PIANO_RT_TLAS, resolve));
    keep_aabb = false;
    REQUIRE(!validate_bvh(top, tlas->gpu_resource_id(), PIANO_RT_TLAS, resolve));
    keep_aabb = true;
    auto corrupt = top;
    write_bytes(corrupt, 436, uint32_t{9});
    REQUIRE(!validate_bvh(corrupt, tlas->gpu_resource_id(), PIANO_RT_TLAS, resolve));
    corrupt = top;
    write_bytes(corrupt, 461, uint8_t{0});
    REQUIRE(!validate_bvh(corrupt, tlas->gpu_resource_id(), PIANO_RT_TLAS, resolve));

    std::array<Triangle, 73> many;
    for (size_t i = 0; i < many.size(); ++i) {
        many[i] = unit;
        many[i].primitive_id = uint32_t(i);
        for (auto& point : many[i].vertices)
            point[0] += float(i) - 40.125f;
    }
    const std::array larger{Geometry{many}};
    auto large_scene = build_scene(engine, larger);
    const auto tree = large_scene.blas[0]->snapshot();
    REQUIRE(validate_bvh(tree, large_scene.blas[0]->gpu_resource_id(), PIANO_RT_BLAS, resolve));
    const auto large_header = read_record<tu_accel_struct_header>(tree, 0);
    const auto large_root = read_record<tu_internal_node>(
        tree, large_header.bvh_ptr - large_scene.blas[0]->gpu_resource_id());
    REQUIRE(large_root.child_count == 8 && large_root.bases[0] == 0xc221);

    // Both triangles have zero-volume boxes separated by one subnormal float.
    const float tiny = std::bit_cast<float>(1u);
    const std::array degenerate{
        Triangle{{Point{}, Point{}, Point{}}},
        Triangle{{Point{tiny, 0, 0}, Point{tiny, 0, 0}, Point{tiny, 0, 0}}},
    };
    const std::array tiny_geometry{Geometry{degenerate}};
    auto tiny_scene = build_scene(engine, tiny_geometry);
    REQUIRE(validate_bvh(tiny_scene.blas[0]->snapshot(), tiny_scene.blas[0]->gpu_resource_id(),
                         PIANO_RT_BLAS, resolve));

    auto empty = build_scene(engine, {});
    REQUIRE(validate_bvh(empty.tlas->snapshot(), empty.tlas->gpu_resource_id(), PIANO_RT_TLAS, resolve));
    const std::array singular{Instance{0, {}}};
    expect_error([&] { (void)build_scene(engine, geometry, singular); });
    const std::array out_of_range{Instance{geometry.size()}};
    expect_error([&] { (void)build_scene(engine, geometry, out_of_range); });

    std::cout << "128/128/64/64 BVH byte layout, quantization, parents, transforms, and residency\n";
}

struct Compilation {
    piano_direct_shader shader{};
    const char* error = nullptr;
    bool initialize = false, proceed = false, confirm = false;
};

int consume(void* context, const uint32_t* words, size_t count, const char* entry,
            uint32_t bindings, uint32_t root_offset, const piano_direct_spec* specs, size_t spec_count,
            const piano_direct_rt_slot* rt_slots, size_t rt_count)
{
    auto& result = *static_cast<Compilation*>(context);
    for (size_t i = 5; i < count;) {
        const unsigned len = words[i] >> 16;
        if (!len || len > count - i)
            return -1;
        const unsigned op = words[i] & 0xffff;
        result.initialize |= op == SpvOpRayQueryInitializeKHR;
        result.proceed |= op == SpvOpRayQueryProceedKHR;
        result.confirm |= op == SpvOpRayQueryConfirmIntersectionKHR;
        i += len;
    }
    const piano_direct_air_abi abi{bindings, root_offset, specs, spec_count, rt_slots, rt_count};
    return piano_direct_compile_air_spirv(PIANO_GPU_CHIP_ID, 0, words, count, entry, &abi,
                                         &result.shader, &result.error);
}

void compiler_test(const char* file)
{
    const auto input = load(file);
    const Size local{64, 1, 1};
    for (const char* entry : {"trace_primitive", "trace_instanced", "trace_paths", "trace_to_texture"}) {
        Compilation result;
        char error[2048]{};
        const int code = piano_direct_translate_air(reinterpret_cast<const uint8_t*>(input.data()),
            input.size(), entry, local.data(), true, nullptr, 0, consume, &result, error, sizeof(error));
        if (code)
            throw std::runtime_error(result.error ? result.error : error);
        const auto& shader = result.shader;
        std::unique_ptr<void, decltype(&std::free)> binary(shader.binary, std::free);
        REQUIRE(result.initialize && result.proceed && result.confirm);
        REQUIRE(shader.uses_ray_intersection && shader.subgroup_size == 64 && shader.uses_root_table);
        const bool primitive = std::string_view(entry) == "trace_primitive";
        REQUIRE(shader.blas_slots == (primitive ? 1u << 7 : 0u));
        REQUIRE(shader.tlas_slots == (primitive ? 0u : 1u << 7));
        if (std::string_view(entry) == "trace_to_texture")
            REQUIRE(shader.bindless_images && shader.bindings == ((1u << 4) | (1u << 7)));

        if (std::getenv("PIANO_TEST_NO_DISASSEMBLY")) {
            std::cout << entry << " OpRayQueryKHR -> Wave64 native RT shader metadata verified\n";
            continue;
        }
        char* assembly = nullptr;
        size_t bytes = 0;
        FILE* stream = open_memstream(&assembly, &bytes);
        REQUIRE(stream);
        isa_decode_options decoder{};
        decoder.gpu_id = 800;
        const auto code_bytes = shader.constant_data_offset ? shader.constant_data_offset : shader.binary_bytes;
        ir3_isa_disasm(binary.get(), int(code_bytes), stream, &decoder);
        fclose(stream);
        std::unique_ptr<char, decltype(&std::free)> text(assembly, std::free);
        REQUIRE(assembly);
        std::string_view program(assembly, bytes);
        unsigned intersections = 0;
        while (!program.empty()) {
            const auto newline = program.find('\n');
            const auto line = program.substr(0, newline);
            if (line.find("ray_intersection ") != std::string_view::npos) {
                // The SY flag synchronizes the result before the first consumer.
                const auto following = newline == std::string_view::npos ?
                    std::string_view{} : program.substr(newline + 1);
                REQUIRE(following.substr(0, following.find('\n')).find("(sy)") != std::string_view::npos);
                ++intersections;
            }
            if (newline == std::string_view::npos)
                break;
            program.remove_prefix(newline + 1);
        }
        REQUIRE(intersections);
        std::cout << entry << " OpRayQueryKHR -> Wave64 OPC_RAY_INTERSECTION, SY on result consumer\n";
    }
}

void fuse_test(const char* file)
{
    auto enabled = detail::make_mock_engine({.raytracing = true});
    auto disabled = detail::make_mock_engine({.raytracing = false});
    REQUIRE(enabled->supports_raytracing());
    REQUIRE(!disabled->supports_raytracing());

    const auto input = load(file);
    const Size local{64, 1, 1};
    expect_error([&] { (void)disabled->compile_air(input, "trace_instanced", local); });
    expect_error([&] { (void)build_scene(*disabled, {}); });
    auto pipeline = enabled->compile_air(input, "trace_instanced", local);
    REQUIRE(pipeline.uses_ray_intersection());
    const std::array geometry{Geometry{std::span(&unit, 1)}};
    const std::array instances{Instance{0}};
    const auto scene = build_scene(*enabled, geometry, instances);
    Engine other_engine(Backend::mock);
    const auto other = build_scene(other_engine, geometry, instances);
    auto in = enabled->allocate(64 * 36);
    auto out = enabled->allocate(64 * 40);
    std::array bindings{Binding{0, in, 0, in.contents().size()},
                        Binding{1, out, 0, out.contents().size()}, Binding{7, in, 0, 128}};
    expect_error([&] { (void)enabled->dispatch(pipeline, bindings, {1, 1, 1}); });
    bindings[2] = scene.blas.front()->bind(7);
    expect_error([&] { (void)enabled->dispatch(pipeline, bindings, {1, 1, 1}); });
    bindings[2] = other.tlas->bind(7);
    expect_error([&] { (void)enabled->dispatch(pipeline, bindings, {1, 1, 1}); });
    REQUIRE(enabled->queue_stats().submitted == 0);
    bindings[2] = scene.tlas->bind(7);
    REQUIRE(enabled->wait(enabled->dispatch(pipeline, bindings, {1, 1, 1})));

    REQUIRE(setenv("PIANO_METAL_DIRECT_COMPUTE", "1", 1) == 0);
    auto frontend = NBDirectComputeEngine::create_if_enabled(Backend::mock);
    REQUIRE(frontend && frontend->supports_raytracing());
}

void texture_test(const char* file)
{
    using namespace texture_fixture;
    struct Trace {
        uint64_t tlas = 0;
        const std::byte* output = nullptr;
        uint32_t row_bytes = 0;
        std::array<bool, 4> tiles{};
    } trace;
    auto transport = detail::make_mock({.context = &trace,
        .complete = +[](void* context, const detail::MockDispatch& dispatch) {
            auto& trace = *static_cast<Trace*>(context);
            REQUIRE(dispatch.acceleration_structures[7] == trace.tlas);
            REQUIRE(std::ranges::equal(dispatch.arguments[4].bytes, std::as_bytes(std::span(camera))));
            REQUIRE(dispatch.images.size() == 1);
            const auto& image = dispatch.images.front();
            REQUIRE(image.bytes.data() == trace.output && image.row_bytes == trace.row_bytes);
            REQUIRE(image.width == grid[0] && image.height == grid[1]);
            const auto match = std::ranges::search(dispatch.air_data, grid);
            REQUIRE(!match.empty() && match.begin() - dispatch.air_data.begin() >= 4);
            const auto* base = match.begin() - 4;
            REQUIRE(base[2] == 0 && base[3] == (7u | 3u << 10));
            REQUIRE(dispatch.local[2] == 1 && dispatch.groups[2] == 1);
            unsigned tile = 0;
            for (unsigned axis = 0; axis < 2; ++axis) {
                const auto full = grid[axis] / local[axis];
                const bool edge = dispatch.local[axis] != local[axis];
                REQUIRE(dispatch.local[axis] == (edge ? grid[axis] % local[axis] : local[axis]));
                REQUIRE(dispatch.groups[axis] == (edge ? 1 : full));
                REQUIRE(base[axis] == (edge ? full : 0));
                tile |= unsigned(edge) << axis;
            }
            REQUIRE(!trace.tiles[tile]);
            trace.tiles[tile] = true;
        }});
    SharedTransport callbacks{
        transport.get(),
        +[](void* ctx, unsigned method, const void* in, size_t bytes, void* out, size_t* length) {
            return static_cast<detail::Transport*>(ctx)->call(method, in, bytes, out, length);
        },
        +[](void* ctx, unsigned token, bool coherent, uintptr_t* address, size_t* length) {
            return static_cast<detail::Transport*>(ctx)->map_cpu(token, coherent, *address, *length);
        },
        +[](void* ctx, unsigned token, uintptr_t address) {
            return static_cast<detail::Transport*>(ctx)->unmap_cpu(token, address);
        },
        transport,
    };
    REQUIRE(setenv("PIANO_METAL_DIRECT_COMPUTE", "1", 1) == 0);
    auto engine = NBDirectComputeEngine::create_if_enabled(callbacks, {UINT64_C(0x101000000), 1024 * 1024});
    REQUIRE(engine && engine->supports_raytracing());
    const auto pipeline = engine->new_pipeline(load(file), "trace_to_texture", local);
    REQUIRE(pipeline.uses_ray_intersection() && pipeline.thread_execution_width() == 64);
    Transform transform = identity;
    transform[0][3] = instance_x;
    const std::array geometry{Geometry{std::span(&unit, 1)}};
    const std::array instances{Instance{0, transform}};
    auto scene = engine->build_scene(geometry, instances);
    auto image = engine->new_texture_2d(PixelFormat::rgba32_float, grid[0], grid[1]);
    trace.tlas = scene.tlas->gpu_resource_id();
    trace.output = image.contents().data();
    trace.row_bytes = image.row_bytes();

    auto encoder = engine->new_encoder();
    encoder.set_pipeline(pipeline);
    encoder.set_acceleration_structure(7, scene.tlas);
    encoder.set_texture(7, image);
    auto uniforms = camera;
    encoder.set_bytes(4, uniforms.data(), sizeof(uniforms));
    uniforms.fill(0);
    encoder.dispatch_threads(grid, local);
    encoder.set_acceleration_structure(7, {});
    scene = {};
    const auto fence = encoder.commit();
    REQUIRE(fence && engine->wait(fence));
    REQUIRE(std::ranges::all_of(trace.tiles, [](bool seen) { return seen; }));
}

} // namespace

int main(int argc, char** argv)
try {
    REQUIRE(argc >= 2);
    const std::string_view test = argv[1];
    if (test == "layout") {
        layout_test();
    } else {
        REQUIRE(argc == 3);
        if (test == "compiler")
            compiler_test(argv[2]);
        else if (test == "fuse")
            fuse_test(argv[2]);
        else if (test == "texture")
            texture_test(argv[2]);
        else
            throw std::runtime_error("unknown RT test");
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
