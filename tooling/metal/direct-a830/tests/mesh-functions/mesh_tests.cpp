// SPDX-License-Identifier: MIT
// An object and a mesh function as compute kernels, the scan between them, and the vertex stage that draws the records.
#include "piano_a830_direct.hpp"
#include "compiler.h"
#include "render/DirectRenderEngine.hpp"
#include "render/DirectRenderMock.hpp"

#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace piano::a830;

static const char* step = "";   // what a refusal of the compiler is about
#define STEP(name, expression) (step = name, expression)
using detail::MockDispatch, detail::make_mock_engine;

#define REQUIRE(what) \
    do { if (!(what)) throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #what); } while (0)

static std::vector<uint32_t> pass(bool object_arguments)
{
    std::vector<uint32_t> words;
    REQUIRE(piano_direct_mesh_pass(object_arguments, &words, +[](void* out, const uint32_t* first, size_t count) {
        static_cast<std::vector<uint32_t>*>(out)->assign(first, first + count);
    }));
    return words;
}

static void compute(std::span<const std::byte> library)
{
    size_t runs = 0;
    auto mock = make_mock_engine({.context = &runs, .complete = +[](void* context, const MockDispatch&) {
        ++*static_cast<size_t*>(context);
    }});
    auto& engine = *mock;
    const auto object = STEP("object info", engine.linked_air_info(library, "quads_object", {}, {}, 0));
    REQUIRE(object.payload_bytes >= 68 && object.payload_words == (object.payload_bytes + 3) / 4);
    REQUIRE(!object.group_words && object.max_total_threads == 4);

    const uint32_t payload = object.payload_bytes;
    const LinkedAirFunction inputs{std::as_bytes(std::span(&payload, 1)), "mesh", {}, {}, LinkedAirVisibility::mesh_inputs};
    const auto mesh = STEP("mesh info", engine.linked_air_info(library, "quads_mesh", {}, {&inputs, 1}, 0));
    REQUIRE(mesh.vertices == 4 && mesh.primitives == 2 && mesh.corners == 3 && mesh.payload_words);
    // A count, four vertices of a position and a uv, two primitives of three indices, a colour and a slice.
    REQUIRE(mesh.group_words == 45);
    // The answers come back from the cache as they went in.
    const auto again = engine.linked_air_info(library, "quads_mesh", {}, {&inputs, 1}, 0);
    REQUIRE(!std::memcmp(&again, &mesh, sizeof(mesh)));

    const auto objects = STEP("objects", engine.compile_linked_air(library, "quads_object", {4, 1, 1}, {}, {}));
    const auto meshes = STEP("meshes", engine.compile_linked_air(library, "quads_mesh", {1, 1, 1}, {}, {&inputs, 1}));
    const auto scan = STEP("scan", engine.compile(pass(false), "main"));
    const auto arguments = STEP("arguments", engine.compile(pass(true), "main"));
    const auto input = engine.allocate(4096), work = engine.allocate(4096), records = engine.allocate(65536),
               status = engine.allocate(64);
    const std::array object_bindings{Binding{0, input, 0, 4096}, Binding{mesh_records_slot, records, 0, 65536},
                                     Binding{mesh_work_slot, work, 0, 4096}};
    const std::array pass_bindings{Binding{0, work, 0, 4096}, Binding{1, status, 0, 64}, Binding{2, input, 0, 4096},
                                   Binding{3, records, 0, 65536}};
    const std::array mesh_bindings{Binding{2, input, 0, 4096}, Binding{mesh_records_slot, records, 0, 65536},
                                   Binding{mesh_work_slot, work, 0, 4096}};
    REQUIRE(STEP("dispatch objects", engine.wait(engine.dispatch(objects, object_bindings, {2, 1, 1}))));
    REQUIRE(STEP("dispatch arguments", engine.wait(engine.dispatch(arguments, pass_bindings, {1, 1, 1}))));
    REQUIRE(STEP("dispatch scan", engine.wait(engine.dispatch(scan, pass_bindings, {1, 1, 1}))));
    DispatchResources area;
    area.render_area = {6, 1};
    REQUIRE(STEP("dispatch meshes", engine.wait(engine.dispatch(meshes, mesh_bindings, {8, 1, 1}, area))));
    REQUIRE(runs == 4);

    try {
        engine.compile_linked_air(library, "taken_mesh", {1, 1, 1}, {}, {});
        REQUIRE(!"a mesh function that uses slot 29 compiles");
    } catch (const std::runtime_error& error) {
        REQUIRE(std::string_view(error.what()).find("uses buffer 29") != std::string_view::npos);
    }
}

static void draws(std::span<const uint8_t> library)
{
    const auto transport = std::make_shared<render::test::GraphicsMock>(true);
    render::DirectRenderEngine engine(transport, {0x100000000, 0x40000000});
    for (const char* entry : {"quads_mesh", "alone_mesh"}) {
        render::PipelineDescriptor descriptor{.vertex = {library, entry}, .fragment = {library, "quads_fragment"}};
        descriptor.formats.color_formats[0] = uint32_t(rop::PixelFormat::BGRA8Unorm);
        const auto program = STEP(entry, engine.create_render_pipeline(descriptor));
        const auto bytes = engine.allocate(65536), work = engine.allocate(4096), target = engine.allocate(64 * 32 * 4);
        render::RenderPass pass{.width = 64, .height = 32};
        pass.colors[0] = render::Attachment{.format = rop::PixelFormat::BGRA8Unorm, .load = tiler::LoadAction::Clear,
            .store = tiler::StoreAction::Store, .backing = {.storage = {target}, .row_pitch = 256}};
        render::RenderEncoder encoder(pass);
        encoder.set_pipeline(program);
        encoder.vertex().buffers[mesh_records_slot] = {bytes};
        encoder.vertex().buffers[mesh_work_slot] = {work};
        encoder.draw({.primitive = vfd::PrimitiveType::Triangle, .vertex_count = 48, .instance_count = 1});
        engine.submit(engine.encode(encoder));
        const auto now = transport->stats();
        REQUIRE(now.submitted && now.retired == now.submitted);
    }
}

int main(int argc, char** argv)
{
    try {
        REQUIRE(argc == 2);
        std::ifstream file(argv[1], std::ios::binary);
        const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), {});
        REQUIRE(!bytes.empty());
        compute(std::as_bytes(std::span(bytes)));
        draws({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
        std::cout << "PASS mesh-functions\n";
    } catch (const std::exception& error) {
        std::cerr << "FAIL mesh-functions: " << step << ": " << error.what() << "\n";
        return 1;
    }
}
