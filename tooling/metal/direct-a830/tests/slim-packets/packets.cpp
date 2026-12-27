// SPDX-License-Identifier: MIT
// Draws that give a stage the same bindings share its preparation, its uploads and its vertex buffer packets, and
// every draw finds what it finds in a pass of its own: the registers, the bytes behind every upload address and the
// draw packet, read from the streams the engine made and from the memory they name.
//   packets DirectRenderTests.metallib SCENE
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type" // Only a function named main may end without a return.
#define main direct_render_main
#include "../../render/DirectRenderTests.cpp"
#undef main
#pragma clang diagnostic pop

namespace {

using piano::a830::detail::Packet;
constexpr uint32_t address_high = 0x1ffff;

uint64_t address(uint32_t low, uint32_t high) { return low | uint64_t(high & address_high) << 32; }

// What the command processor has set up when it gets to a draw, all of it from one child stream.
struct Found {
    Registers regs;
    std::map<std::pair<uint32_t, uint32_t>, std::vector<uint32_t>> loads; // CP_LOAD_STATE6, by packet and destination
    std::vector<uint32_t> draw;
    std::vector<std::array<uint64_t, 2>> copies; // {to, from}: the words of an indirect draw
    unsigned cleans = 0;                          // since the draw before

    // The driver block of a stage, and its bytes.
    std::pair<uint64_t, uint64_t> data(uint32_t block) const
    {
        for (const auto& [key, words] : loads)
            if ((key.second & CP_LOAD_STATE6_0_STATE_BLOCK__MASK) == uint32_t(CP_LOAD_STATE6_0_STATE_BLOCK(a6xx_state_block(block))))
                return {address(words[3], words[4]), uint64_t(words[4] >> 17) * 16};
        return {};
    }
};

std::vector<Found> followed(std::span<const uint32_t> child)
{
    std::vector<Found> result;
    Found now;
    for (const auto& packet : packets(child)) {
        record(now.regs, packet);
        if (packet.register_write)
            continue;
        if (packet.id == CP_LOAD_STATE6_GEOM || packet.id == CP_LOAD_STATE6_FRAG)
            now.loads[{packet.id, packet.payload[0]}] = {packet.payload.begin(), packet.payload.end()};
        if (packet.id == CP_MEM_TO_MEM)
            now.copies.push_back({address(packet.payload[1], packet.payload[2]), address(packet.payload[3], packet.payload[4])});
        if (packet.id == CP_EVENT_WRITE7 && (packet.payload[0] & 0xff) == CACHE_CLEAN)
            ++now.cleans;
        if (draw_packet(packet)) {
            now.draw = {packet.payload.begin(), packet.payload.end()};
            now.draw.push_back(packet.id);
            result.push_back(now);
            now.copies.clear();
            now.cleans = 0;
        }
    }
    return result;
}

struct Test {
    std::shared_ptr<IovaMap> io;
    DirectRenderEngine engine;
    std::vector<uint8_t> library;
    RenderBuffer vertices, more_vertices, indices, constants;
    tex::TextureLayout layout = tex::TextureLayout::create({.width = 64, .height = 64});
    RenderBuffer images;
    RenderPipeline bases, quad_textured, pointer, strided, scratch, plain;
    uint32_t width = 64, height = 32;
    Mode mode = Mode::Sysmem;
    std::vector<RenderBuffer> named; // the application's memory
    const SampledResource* image_ = nullptr;

    explicit Test(std::vector<uint8_t> bytes, uint32_t pins = NativeAdrenoAbiMaxPins)
        : io(std::make_shared<IovaMap>(std::make_shared<test::GraphicsMock>(
              true, piano::a830::detail::MockOptions{.submit_pin_limit = pins}))),
          engine(io, render_aperture), library(std::move(bytes))
    {
        const std::array<std::array<Vertex, 4>, 2> two{quad, quad};
        vertices = kept(buffer(engine, two));
        more_vertices = kept(buffer(engine, two));
        indices = kept(buffer(engine, ::indices));
        constants = kept(engine.allocate(4096));
        for (size_t i = 0; i < 1024; ++i)
            reinterpret_cast<float*>(constants.contents().data())[i] = float(i) / 4096;
        images = kept(engine.allocate(2 * layout.size_bytes()));
        const auto make = [&](std::string_view vs, std::string_view fs) {
            return engine.create_render_pipeline(pipeline(library, vs, fs, rop::PixelFormat::BGRA8Unorm));
        };
        bases = make("bases_vs", "textured_fs");
        quad_textured = make("quad_vs", "textured_fs");
        pointer = make("quad_vs", "pointer_fs");
        scratch = make("quad_vs", "private_scratch_fs");
        plain = make("mesh_vs", "flat_fs");
        auto descriptor = pipeline(library, "pulled_vs", "ca_solid_fs", rop::PixelFormat::BGRA8Unorm);
        descriptor.attributes[0] = {vfd::VertexFormat::Float3, 0, 0};
        descriptor.attributes[1] = {vfd::VertexFormat::Int, 12, 0};
        descriptor.layouts[0].stride = PIANO_RENDER_VERTEX_STRIDE_DYNAMIC;
        strided = engine.create_render_pipeline(descriptor);
    }
    RenderBuffer kept(RenderBuffer memory)
    {
        named.push_back(memory);
        return memory;
    }

    RenderPass pass()
    {
        RenderPass result{.width = width, .height = height, .mode = mode};
        result.colors[0] = color(kept(engine.allocate(uint64_t(width) * 4 * height)), width * 4);
        return result;
    }
    SampledTexture image(unsigned i) { return {{images, i * layout.size_bytes(), layout.size_bytes()}, layout, {}}; }

    // As Core Animation does it: every draw binds all it uses. The front end keeps the record of an equal texture.
    void bind(RenderEncoder& encoder, const RenderPipeline& program, uint32_t offset = 0)
    {
        encoder.set_pipeline(program);
        encoder.vertex().buffers[0] = {vertices};
        encoder.vertex().buffers[1] = encoder.vertex().buffers[2] = {constants, offset, 64};
        encoder.fragment().buffers[4] = {constants, offset, 64};
        if (!encoder.fragment().textures[0] || encoder.fragment().textures[0] != image_)
            encoder.set_texture(RenderStage::Fragment, 0, image(0));
        image_ = encoder.fragment().textures[0];
        encoder.fragment().samplers[0] = tex::SamplerSpec{};
    }

    struct Encoded {
        RenderCommands commands;
        uint64_t preparations, uses;
        std::vector<Found> rendering, binning;
        std::vector<NativeAdrenoSubmitCommands> jobs;
    };
    Encoded encode(const RenderEncoder& encoder)
    {
        const auto before = encode_stats();
        Encoded result{.commands = engine.encode(encoder)};
        const auto after = encode_stats();
        result.preparations = after.stage_preparations - before.stage_preparations;
        result.uses = after.reused_stages - before.reused_stages;
        for (const auto& stream : result.commands.streams()) {
            for (const auto child : {&CommandInfo::rendering, &CommandInfo::binning}) {
                auto draws = followed(stream.*child);
                auto& to = child == &CommandInfo::rendering ? result.rendering : result.binning;
                std::ranges::move(draws, std::back_inserter(to));
            }
        }
        io->manifests_.clear();
        require(engine.submit(result.commands) != 0, "the pass runs");
        result.jobs = std::move(io->manifests_);
        return result;
    }

    const uint32_t* memory(uint64_t iova, uint64_t bytes) const
    {
        const auto* host = io->host(iova, bytes);
        require(host != nullptr, "an upload is in memory");
        return reinterpret_cast<const uint32_t*>(host);
    }

    // The words are equal, or are two addresses of equal bytes: of a table, of its table of reachable ranges.
    void same_block(const uint32_t* a, const uint32_t* b, size_t words, const std::string& what, unsigned depth = 0) const
    {
        bool roots = false;
        for (size_t i = 0; i < words; ++i) {
            if (a[i] == b[i])
                continue;
            const auto differs = what + " word " + std::to_string(i) + ": " + std::to_string(a[i]) + " and " + std::to_string(b[i]);
            require(depth < 2 && i + 1 < words, differs);
            const uint64_t one = address(a[i], a[i + 1]), other = address(b[i], b[i + 1]);
            using Roots = piano::a830::detail::RootTable;
            const bool image = what.ends_with("descriptor");
            require(!depth || i + 4 < words, differs);
            const uint32_t size = !image && !depth && i + 2 < words && a[i + 2] == b[i + 2] ? a[i + 2] : 0;
            const uint64_t bytes = image ? 4096 :                   // the image of an unbound texture
                depth ? a[i + 4] * sizeof(Roots::Entry) :           // {address, first, count} of the reachable ranges
                size ? size : std::exchange(roots, true) ? 32 : sizeof(Roots); // a table's {address, bytes}; root table, status
            require((a[i + 1] & ~address_high) == (b[i + 1] & ~address_high) && io->host(one, bytes) && io->host(other, bytes), differs);
            for (const auto& mine : named)
                require(one < mine.gpu_address() || one >= mine.gpu_address() + mine.size(), differs + " (the application's memory)");
            same_block(memory(one, bytes), memory(other, bytes), bytes / 4, differs + " behind the address", depth + 1);
            ++i;
        }
    }

    void same_draw(const Found& in_pass, const Found& alone, const RenderPipeline& program, bool binning, const std::string& what) const
    {
        require(in_pass.draw == alone.draw, what + " has another draw packet");
        const auto base = [](unsigned set) { return __SP_GFX_BINDLESS_BASE_DESCRIPTOR<A8XX>(set, {}).reg; };
        for (const auto& [reg, value] : alone.regs) {
            const auto found = in_pass.regs.find(reg);
            require(found != in_pass.regs.end(), what + " misses register " + std::to_string(reg));
            if ((reg & ~1u) == base(0) || reg == base(0) + 1 || reg == base(1) || reg == base(1) + 1)
                continue;
            require(found->second == value, what + " finds another value in register " + std::to_string(reg));
        }
        for (const auto set : {0u, 1u}) {
            const auto a = in_pass.regs.at(base(set)), b = alone.regs.at(base(set));
            require((a & 63) == (b & 63), what + " has another kind of heap");
            const auto heap = address(a & ~63u, in_pass.regs.at(base(set) + 1)), other = address(b & ~63u, alone.regs.at(base(set) + 1));
            require(!heap == !other, what + " has a heap where it had none");
            if (!heap)
                continue;
            const auto resources = program.resources(set ? gfx::Program::Fragment :
                                                     binning ? gfx::Program::BinningVertex : gfx::Program::RenderingVertex);
            for (const auto& resource : resources)
                for (uint32_t i = 0; i < gfx_resource_slots(&resource); ++i)
                    same_block(memory(heap + 64 * (resource.heap_index + i), 64), memory(other + 64 * (resource.heap_index + i), 64),
                               16, what + " descriptor");
        }
        require(in_pass.loads.size() >= alone.loads.size(), what + " loads less");
        for (const auto& [key, words] : alone.loads) {
            const auto found = in_pass.loads.find(key);
            require(found != in_pass.loads.end() && words.size() == 5 && found->second[4] >> 17 == words[4] >> 17,
                    what + " has another constant buffer");
            const auto one = address(found->second[3], found->second[4]), other = address(words[3], words[4]);
            const uint64_t bytes = uint64_t(words[4] >> 17) * 16;
            same_block(memory(one, bytes), memory(other, bytes), bytes / 4, what + " block " + std::to_string(key.second));
        }
        require(in_pass.copies.size() == alone.copies.size(), what + " has other copies");
        for (size_t i = 0; i < alone.copies.size(); ++i)
            require(in_pass.copies[i][1] == alone.copies[i][1], what + " copies another word");
    }

    // Every draw of the encoder against a pass with that draw alone, whose job also says what memory it needs.
    void each_as_alone(const RenderEncoder& encoder, const Encoded& all)
    {
        const auto draws = encoder.draws();
        require(all.rendering.size() == draws.size(), "a draw packet for each draw");
        require(all.binning.empty() || all.binning.size() == draws.size(), "a binned draw for each draw");
        std::set<uint64_t> needed;
        for (size_t i = 0; i < draws.size(); ++i) {
            RenderEncoder one(encoder.pass());
            one.set_pipeline(draws[i].pipeline);
            one.vertex() = *draws[i].vertex;
            one.fragment() = *draws[i].fragment;
            one.state() = draws[i].state;
            one.draw(draws[i].command, draws[i].index_buffer, draws[i].indirect_args, draws[i].primitive_restart,
                     draws[i].provoking_vertex_last);
            const auto alone = encode(one);
            const auto what = "draw " + std::to_string(i);
            require(alone.rendering.size() == 1 && alone.preparations == 2, what + " alone prepares its two stages");
            same_draw(all.rendering[i], alone.rendering[0], draws[i].pipeline, false, what);
            if (!all.binning.empty() && !alone.binning.empty())
                same_draw(all.binning[i], alone.binning[0], draws[i].pipeline, true, what + " binned");
            for (const auto& memory : named)
                for (const auto& job : alone.jobs)
                    if (io->named(job, memory.gpu_address(), memory.size()))
                        needed.insert(memory.gpu_address());
        }
        for (const auto& memory : named) {
            const bool found = std::ranges::any_of(all.jobs, [&](const auto& job) {
                return io->named(job, memory.gpu_address(), memory.size());
            });
            require(found == needed.contains(memory.gpu_address()), "the pass names the memory its draws reach, and no other");
        }
    }
};

const vfd::Draw triangle{.vertex_count = 3, .instance_count = 1};

size_t blocks(std::span<const Found> draws, uint32_t block)
{
    std::set<uint64_t> places;
    for (const auto& draw : draws)
        places.insert(draw.data(block).first);
    return places.size();
}

void equal(uint64_t found, uint64_t expected, const std::string& what)
{
    require(found == expected, what + ": " + std::to_string(found) + ", not " + std::to_string(expected));
}

// One pipeline: draws that bind the same again, or draw another part of the same.
void repeated(Test& t)
{
    RenderEncoder encoder(t.pass());
    for (unsigned i = 0; i < 16; ++i) {
        t.bind(encoder, t.quad_textured);
        encoder.state().scissor = rop::ScissorRect{0, 0, int32_t(i + 1), 16};
        encoder.draw({.vertex_count = i % 2 ? 4u : 3u, .instance_count = i + 1});
    }
    const auto all = t.encode(encoder);
    equal(all.preparations, 2, "preparations for 16 draws with the same bindings");
    equal(all.uses, 32, "stages bound");
    equal(blocks(all.rendering, SB6_VS_SHADER), 1, "vertex blocks uploaded");
    equal(blocks(all.rendering, SB6_FS_SHADER), 1, "fragment blocks uploaded");
    t.each_as_alone(encoder, all);

    // Instanced elements: only the draw's own word is another one.
    RenderEncoder elements(t.pass());
    for (unsigned i = 0; i < 16; ++i) {
        t.bind(elements, t.bases);
        elements.draw({.vertex_count = 3, .instance_count = 1, .base_vertex = i / 8, .base_instance = i / 2});
    }
    const auto some = t.encode(elements);
    equal(some.preparations, 2, "preparations for 16 draws that differ in their base words");
    equal(blocks(some.rendering, SB6_VS_SHADER), 8, "vertex blocks for 8 pairs of base words");
    equal(blocks(some.rendering, SB6_FS_SHADER), 1, "fragment blocks uploaded");
    t.each_as_alone(elements, some);
}

// Pipelines in turns, as a list of layers has them; each has bindings of its own.
void alternating(Test& t)
{
    RenderEncoder encoder(t.pass());
    const std::array programs{&t.quad_textured, &t.bases, &t.pointer};
    auto reachable = std::make_shared<IndirectResources>();
    reachable->buffers.push_back({t.more_vertices});
    const auto pointer = t.kept(buffer(t.engine, t.more_vertices.gpu_address()));
    for (unsigned i = 0; i < 24; ++i) {
        const auto p = i % programs.size();
        t.bind(encoder, *programs[p], uint32_t(p) * 256);
        encoder.fragment().indirect = p == 2 ? reachable : nullptr;
        if (p == 2)
            encoder.fragment().buffers[4] = {pointer};
        encoder.state().scissor = rop::ScissorRect{0, 0, int32_t(i + 1), 16};
        encoder.draw(triangle);
    }
    const auto all = t.encode(encoder);
    equal(all.preparations, 6, "preparations for three pipelines in turns");
    equal(blocks(all.rendering, SB6_VS_SHADER), 3, "vertex blocks uploaded");
    // A function that checks its pointers has a status word for each draw.
    equal(blocks(all.rendering, SB6_FS_SHADER), 2 + 8, "fragment blocks uploaded");
    t.each_as_alone(encoder, all);
}

// One thing changes before the fifth of eight draws, which take turns with another pipeline's. The stages that read it
// are prepared again, and no other.
void changes(Test& t)
{
    struct Case {
        const char* name;
        unsigned preparations; // beside the two of each pipeline
        std::function<void(RenderEncoder&, vfd::Draw&)> change;
        const RenderPipeline* program = nullptr;
    };
    const auto lease = std::make_shared<int>(0);
    const std::vector<Case> cases{
        {"nothing", 0, [](auto&, auto&) {}},
        {"a fragment buffer's offset", 1, [&](auto& e, auto&) { e.fragment().buffers[4] = {t.constants, 512, 64}; }},
        {"a fragment buffer's length", 1, [&](auto& e, auto&) { e.fragment().buffers[4] = {t.constants, 0, 32}; }},
        {"a vertex buffer's offset", 1, [&](auto& e, auto&) { e.vertex().buffers[1] = {t.constants, 512, 64}; }},
        {"an attribute buffer", 0, [&](auto& e, auto&) { e.vertex().buffers[0] = {t.more_vertices}; }},
        {"an attribute buffer's offset", 0, [&](auto& e, auto&) { e.vertex().buffers[0] = {t.vertices, sizeof(quad)}; }},
        {"a slot no stage reads", 0, [&](auto& e, auto&) { e.fragment().buffers[9] = {t.more_vertices}; }},
        {"a dynamic stride", 0, [](auto& e, auto&) { e.vertex().attribute_strides[0] = 48; }, &t.strided},
        {"a texture", 1, [&](auto& e, auto&) { e.set_texture(RenderStage::Fragment, 0, t.image(1)); }},
        {"a texture's view", 1, [&](auto& e, auto&) {
            auto image = t.image(0);
            std::swap(image.view.swizzle[0], image.view.swizzle[2]);
            e.set_texture(RenderStage::Fragment, 0, std::move(image));
        }},
        {"no texture", 1, [](auto& e, auto&) { e.clear_texture(RenderStage::Fragment, 0); }},
        {"a sampler", 1, [](auto& e, auto&) { e.fragment().samplers[0]->mag_filter = tex::Filter::linear; }},
        {"a sampler's word for the function", 1, [](auto& e, auto&) { e.fragment().sampler_words[0] = 5; }},
        {"no sampler", 1, [](auto& e, auto&) { e.fragment().samplers[0].reset(); }},
        {"no fragment buffer", 1, [](auto& e, auto&) { e.fragment().buffers[4] = {}; }},
        // A heap that gave the range away and got it back: the same address, other memory to keep alive.
        {"another life of the same range", 1, [&](auto& e, auto&) {
            e.fragment().buffers[4] = {t.constants.suballocate(0, 64, lease), 0, 64};
        }},
        {"the instances", 0, [](auto&, auto& command) { command.instance_count = 7; }},
        {"the vertices", 0, [](auto&, auto& command) { command.vertex_count = 4; }},
        {"the base words, which no stage reads", 0, [](auto&, auto& command) { command.base_vertex = 1; command.base_instance = 2; }},
        {"the base instance", 0, [](auto&, auto& command) { command.base_instance = 2; }, &t.bases},
        {"the base vertex", 0, [](auto&, auto& command) { command.base_vertex = 1; }, &t.bases},
        {"the viewport", 0, [](auto& e, auto&) { e.state().viewport = rop::Viewport{0, 0, 16, 16, 0, 1}; }},
        {"the cull mode", 0, [](auto& e, auto&) { e.state().rasterizer.cull_mode = rop::CullMode::Back; }},
        {"the blend colour", 4, [](auto& e, auto&) { e.state().blend_color[2] = 0.5f; }},
        {"the amplification", 4, [](auto& e, auto&) { e.state().amplification.index = 1; }},
    };
    for (const auto& c : cases)
        try {
            const auto& program = c.program ? *c.program : t.quad_textured;
            RenderEncoder encoder(t.pass());
            encoder.vertex().attribute_strides[0] = 24;
            vfd::Draw command = triangle;
            t.bind(encoder, program);
            for (unsigned i = 0; i < 8; ++i) {
                if (i == 4)
                    c.change(encoder, command);
                encoder.set_pipeline(program);
                encoder.draw(command);
                encoder.set_pipeline(t.plain); // It reads none of what changes.
                encoder.draw(triangle);
            }
            const auto all = t.encode(encoder);
            equal(all.preparations, 4 + c.preparations, "preparations");
            t.each_as_alone(encoder, all);
        } catch (const std::exception& error) {
            throw std::runtime_error(std::string("change of ") + c.name + ": " + error.what());
        }
}

// The command processor writes the words of an indirect draw when it gets there: into a block of that draw alone.
void indirect(Test& t)
{
    RenderEncoder encoder(t.pass());
    std::vector<RenderBuffer> arguments;
    for (unsigned i = 0; i < 4; ++i)
        arguments.push_back(t.kept(buffer(t.engine, std::array<uint32_t, 5>{3, 1, 0, i, 2 * i})));
    for (unsigned i = 0; i < 8; ++i) {
        t.bind(encoder, t.bases);
        if (i % 2)
            encoder.draw({.indirect = true, .index_type = vfd::IndexType::UInt16, .instance_count = 1}, {t.indices}, {arguments[i / 2]});
        else
            encoder.draw(triangle);
    }
    const auto all = t.encode(encoder);
    equal(all.preparations, 16, "preparations: an indirect draw shares with none");
    std::set<uint64_t> written;
    for (size_t i = 0; i < 8; ++i) {
        const auto& draw = all.rendering[i];
        require(!draw.copies.empty() == bool(i % 2), "an indirect draw takes its words from its arguments");
        const auto [data, bytes] = draw.data(SB6_VS_SHADER);
        for (const auto& [to, from] : draw.copies) {
            const auto place = arguments[i / 2].gpu_address();
            require(to >= data && to + 4 <= data + bytes && from >= place && from + 4 <= place + 20, "the draw's block, from its arguments");
            require(written.insert(to).second, "no two copies write one word");
        }
        for (size_t j = 0; j < i; ++j)
            require(!(i % 2) || all.rendering[j].data(SB6_VS_SHADER).first != data, "a block that is written has one draw");
    }
    // The values are the arguments', and another pass of the same encoder reads them again.
    for (const uint32_t more : {0u, 5u}) {
        for (unsigned i = 0; i < 4; ++i)
            reinterpret_cast<uint32_t*>(arguments[i].contents().data())[4] = 2 * i + more;
        t.each_as_alone(encoder, t.encode(encoder));
    }
}

void mixed(Test& t, RenderEncoder& encoder, unsigned draws)
{
    for (unsigned i = 0; i < draws; ++i) {
        const auto& program = i % 3 == 0 ? t.quad_textured : i % 3 == 1 ? t.bases : t.strided;
        t.bind(encoder, program, i % 12 < 6 ? 0 : 256);
        encoder.vertex().attribute_strides[0] = 24;
        encoder.draw({.vertex_count = 3, .instance_count = 1, .base_instance = i % 5});
    }
}

// Both child streams of a binned pass read one upload of a stage.
void binning(Test& t)
{
    t.mode = Mode::Gmem;
    t.width = 2048;
    t.height = 1536;
    RenderEncoder encoder(t.pass());
    mixed(t, encoder, 24);
    const auto all = t.encode(encoder);
    require(all.commands.streams().size() == 1 && all.binning.size() == 24, "the pass is binned");
    // The bindings of each pipeline change three times; the vertex stage of `bases` reads none of what changes.
    equal(all.preparations, 24 - 3, "preparations, of which none is for a binning program");
    equal(all.uses, 72, "stages bound in both children");
    for (size_t i = 0; i < 24; ++i)
        if (i % 3 != 1)
            require(all.rendering[i].data(SB6_VS_SHADER) == all.binning[i].data(SB6_VS_SHADER), "both children read one block");
    t.each_as_alone(encoder, all);
}

// A pass in several chunks: each has uploads of its own, whatever its draws share with an earlier one's.
void chunks(Test& t)
{
    RenderEncoder encoder(t.pass());
    std::vector<RenderBuffer> own;
    for (unsigned i = 0; i < 96; ++i) {
        own.push_back(t.kept(buffer(t.engine, std::array<std::array<Vertex, 4>, 2>{quad, quad})));
        t.bind(encoder, i % 2 ? t.bases : t.quad_textured);
        encoder.vertex().buffers[0] = {own.back()};
        encoder.draw({.vertex_count = 3, .instance_count = 1, .base_instance = i / 16});
    }
    const auto all = t.encode(encoder);
    require(all.commands.streams().size() > 1, "the job's pins split the pass");
    equal(all.preparations, 4, "preparations for a pass in several chunks and its attempts");
    size_t first = 0;
    std::set<uint64_t> blocks_before;
    for (size_t c = 0; c < all.commands.streams().size(); ++c) {
        const auto draws = followed(all.commands.streams()[c].rendering);
        std::set<uint64_t> blocks_now;
        for (const auto& draw : draws)
            for (const auto block : {SB6_VS_SHADER, SB6_FS_SHADER}) {
                const auto [data, bytes] = draw.data(block);
                blocks_now.insert(data);
                require(t.io->named(all.jobs[c], data, bytes), "a chunk's job names the uploads its draws read");
            }
        for (const auto data : blocks_now)
            require(!blocks_before.contains(data), "a chunk reads its own uploads");
        blocks_before.merge(blocks_now);
        for (size_t i = 0; i < draws.size(); ++i)
            require(t.io->named(all.jobs[c], own[first + i].gpu_address(), 1) && t.io->named(all.jobs[c], t.images.gpu_address(), 1) &&
                    t.io->named(all.jobs[c], t.constants.gpu_address(), 1), "a chunk's job names what its draws share with an earlier chunk");
        first += draws.size();
    }
    t.each_as_alone(encoder, all);
}

// A draw samples the pass's target: it alone waits for what is drawn there, and so does each later one that does.
void feedback(Test& t)
{
    const auto pass = t.pass();
    RenderEncoder encoder(pass);
    const auto target = tex::TextureLayout::create({.width = 64, .height = 32});
    for (unsigned i = 0; i < 12; ++i) {
        t.bind(encoder, i % 2 ? t.bases : t.quad_textured);
        if (i % 4 == 3)
            encoder.set_texture(RenderStage::Fragment, 0, SampledTexture{pass.colors[0]->backing.storage, target, {}});
        encoder.draw(triangle);
    }
    const auto all = t.encode(encoder);
    // Every texture of `bases` is another than its last draw's, and `quad_textured` binds the first again twice.
    equal(all.preparations, 4 + 5 + 2, "preparations");
    for (size_t i = 0; i < 12; ++i)
        require(bool(all.rendering[i].cleans) == (i % 4 == 3), "draw " + std::to_string(i) + " waits if it reads the target");
    t.each_as_alone(encoder, all);
}

// The pass draws into another surface than the application's, which a draw samples: no draw reads what is drawn.
void moved_attachment(Test& t)
{
    // Its last row ends with the image, and a clear writes whole blocks.
    const auto output = t.kept(t.engine.allocate(8192));
    RenderPass pass{.width = 62, .height = 30, .mode = Mode::Sysmem};
    pass.colors[0] = color(output, 256);
    pass.colors[0]->backing.storage.length = 29 * 256 + 62 * 4;
    RenderEncoder encoder(pass);
    const auto target = tex::TextureLayout::create({.width = 62, .height = 30, .linear_import = tex::LinearImport{256}});
    for (unsigned i = 0; i < 8; ++i) {
        t.bind(encoder, t.quad_textured);
        if (i >= 4)
            encoder.set_texture(RenderStage::Fragment, 0, SampledTexture{{output}, target, {}});
        encoder.draw(triangle);
    }
    const auto all = t.encode(encoder);
    require(std::ranges::none_of(all.rendering, [](const Found& draw) { return draw.cleans; }),
            "no draw waits for the moved attachment");
    // The last four draws each bind the attachment anew.
    equal(all.preparations, 1 + 1 + 4, "preparations: a moved attachment asks for none");
    t.each_as_alone(encoder, all);
}

// Private memory goes in turns between two ranges while the bindings are shared.
void private_memory(Test& t)
{
    RenderEncoder encoder(t.pass());
    for (unsigned i = 0; i < 6; ++i) {
        t.bind(encoder, t.scratch);
        encoder.draw(triangle);
    }
    const auto all = t.encode(encoder);
    equal(all.preparations, 2, "preparations");
    equal(blocks(all.rendering, SB6_FS_SHADER), 1, "fragment blocks uploaded");
    const auto low = pack_A6XX_SP_PS_PVT_MEM_BASE({.qword = 0}).reg;
    for (size_t i = 1; i < 6; ++i)
        require(all.rendering[i].regs.at(low) != all.rendering[i - 1].regs.at(low) &&
                (i < 2 || all.rendering[i].regs.at(low) == all.rendering[i - 2].regs.at(low)), "two ranges in turns");
}

} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        try {
            require(argc == 3, "usage: slim-packets DirectRenderTests.metallib SCENE");
            const std::string_view scene(argv[2]);
            Test t(read_file(argv[1]), scene == "chunks" ? 48 : NativeAdrenoAbiMaxPins);
            const std::pair<std::string_view, void (*)(Test&)> scenes[] = {
                {"repeated", repeated}, {"alternating", alternating}, {"changes", changes}, {"indirect", indirect},
                {"binning", binning}, {"chunks", chunks}, {"feedback", feedback}, {"moved-attachment", moved_attachment},
                {"scratch", private_memory}};
            for (const auto& [name, run] : scenes)
                if (name == scene) {
                    run(t);
                    std::cout << "PASS " << scene << "\n";
                    return 0;
                }
            throw std::runtime_error("no such scene");
        } catch (const std::exception& error) {
            std::cerr << "FAIL " << error.what() << "\n";
            return 1;
        }
    }
}
