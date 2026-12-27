// SPDX-License-Identifier: MIT
// The images of scenes.hpp from the Direct driver, without a GPU: the engine encodes each pass, and a model of the
// hardware follows the stream it submits. Vertices come from the draw packet and the fetch registers, both
// stages from the NIR given to ir3 with the driver blocks the stream loads, tests and blending from the raster
// registers, loads, clears, stores and resolves from the tile and 2D events.
//   draw_images draws.metallib [scene]
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type" // Only a function named main may end without a return.
#define main direct_render_main
#include "../../render/DirectRenderTests.cpp"
#undef main
#pragma clang diagnostic pop
#include "../../render/DirectPatchModel.cpp"

#include "compiler/nir/nir_builder.h"
#include "scenes.hpp"

namespace {

using piano::a830::detail::Packet;

// ---- One stage, as ir3 receives it --------------------------------------------------------------------------

// What the interpreter of DirectPatchModel.cpp knows only as an input or an output has a number here.
enum Key : unsigned {
    key_vertex_id = 2000, key_instance_id, key_frag_coord, key_front_face, key_sample_id, key_first_vertex, key_base_instance,
    key_pixel, key_pixel_linear, key_sample, key_sample_linear, key_centroid, key_centroid_linear,
    key_killed = 3000, key_stores = 4000, // Then address low, high and value for each store.
};
constexpr unsigned corner_step = 256, corner_first = 3; // Corner k's varying v is at v + k * 256, the flat one after them.

struct Rewrite {
    unsigned stores = 0;
    bool fragment = false;
};

bool rewrite(nir_builder* b, nir_intrinsic_instr* intr, void* data)
{
    auto& state = *static_cast<Rewrite*>(data);
    b->cursor = nir_before_instr(&intr->instr);
    const auto input = [&](unsigned key, unsigned components, unsigned bits, unsigned first = 0) {
        return nir_load_input(b, components, bits, nir_imm_int(b, int(key)), .component = first, .dest_type = nir_type_uint32,
                              .io_semantics = {.location = 0, .num_slots = 1});
    };
    const auto output = [&](unsigned key, nir_def* value, unsigned component = 0) {
        nir_store_output(b, value, nir_imm_int(b, int(key)), .write_mask = nir_component_mask(value->num_components),
                         .component = component, .src_type = nir_type_uint32, .io_semantics = {.location = 0, .num_slots = 1});
    };
    const auto give = [&](unsigned key) {
        nir_def_replace(&intr->def, input(key, intr->def.num_components, 32));
        return true;
    };
    const bool linear = intr->intrinsic >= 0 && nir_intrinsic_has_interp_mode(intr) &&
                        nir_intrinsic_interp_mode(intr) == INTERP_MODE_NOPERSPECTIVE;
    switch (intr->intrinsic) {
    case nir_intrinsic_load_vertex_id: return give(key_vertex_id);
    case nir_intrinsic_load_instance_id: return give(key_instance_id);
    case nir_intrinsic_load_first_vertex:
    case nir_intrinsic_load_base_vertex: return give(key_first_vertex);
    case nir_intrinsic_load_base_instance: return give(key_base_instance);
    case nir_intrinsic_load_frag_coord:
    case nir_intrinsic_load_frag_coord_unscaled_ir3: return give(key_frag_coord);
    case nir_intrinsic_load_sample_id: return give(key_sample_id);
    case nir_intrinsic_load_front_face:
        nir_def_replace(&intr->def, nir_ine_imm(b, input(key_front_face, 1, 32), 0));
        return true;
    case nir_intrinsic_load_barycentric_pixel: return give(linear ? key_pixel_linear : key_pixel);
    case nir_intrinsic_load_barycentric_sample: return give(linear ? key_sample_linear : key_sample);
    case nir_intrinsic_load_barycentric_centroid: return give(linear ? key_centroid_linear : key_centroid);
    case nir_intrinsic_load_input: {
        if (!state.fragment)
            return false;
        const unsigned slot = nir_intrinsic_io_semantics(intr).location + unsigned(nir_src_as_uint(intr->src[0]));
        nir_def_replace(&intr->def, input(slot + corner_first * corner_step, intr->def.num_components, intr->def.bit_size,
                                          nir_intrinsic_component(intr)));
        return true;
    }
    case nir_intrinsic_load_interpolated_input: {
        // bary.f: the first corner and the two differences, all in floats.
        const unsigned slot = nir_intrinsic_io_semantics(intr).location + unsigned(nir_src_as_uint(intr->src[1]));
        nir_def* corner[3];
        for (unsigned k = 0; k < 3; ++k)
            corner[k] = input(slot + k * corner_step, intr->def.num_components, 32, nir_intrinsic_component(intr));
        nir_def *i = nir_channel(b, intr->src[0].ssa, 0), *j = nir_channel(b, intr->src[0].ssa, 1);
        nir_def* value = nir_fadd(b, corner[0], nir_fadd(b, nir_fmul(b, nir_fsub(b, corner[1], corner[0]), i),
                                                         nir_fmul(b, nir_fsub(b, corner[2], corner[0]), j)));
        nir_def_replace(&intr->def, intr->def.bit_size == 16 ? nir_f2f16(b, value) : value);
        return true;
    }
    case nir_intrinsic_demote:
    case nir_intrinsic_terminate:
        output(key_killed, nir_imm_int(b, 1));
        nir_instr_remove(&intr->instr);
        return true;
    case nir_intrinsic_demote_if:
    case nir_intrinsic_terminate_if: {
        nir_def* before = nir_load_output(b, 1, 32, nir_imm_int(b, key_killed), .dest_type = nir_type_uint32,
                                          .io_semantics = {.location = 0, .num_slots = 1});
        output(key_killed, nir_bcsel(b, intr->src[0].ssa, nir_imm_int(b, 1), before));
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_store_global: {
        require(intr->src[0].ssa->bit_size == 32 && intr->src[0].ssa->num_components == 1, "a scene stores words");
        const unsigned key = key_stores + state.stores++;
        output(key, nir_unpack_64_2x32(b, intr->src[1].ssa));
        output(key, intr->src[0].ssa, 2);
        nir_instr_remove(&intr->instr);
        return true;
    }
    default: return false;
    }
}

struct Shaders {
    gfx_native* native = nullptr;
    const char* error = nullptr;
    nir_shader *vertex = nullptr, *fragment = nullptr;
    Shaders(std::span<const uint8_t> library, const PipelineDescriptor& descriptor)
    {
        gfx_air_options air{.samples = descriptor.formats.samples, .depth_format = descriptor.formats.depth_format,
                            .amplification_max = descriptor.formats.amplification_max,
                            .amplification_count = descriptor.formats.amplification_count};
        std::ranges::copy(descriptor.formats.color_formats, air.color_formats);
        const auto consume = [](void* context, const gfx_air_stage* const* stages) {
            auto& self = *static_cast<Shaders*>(context);
            const gfx_texture_classes classes[2] = {};
            self.native = gfx_compile_native(stages, classes, &self.error);
            return self.native ? 0 : -1;
        };
        const std::string vs(descriptor.vertex.entry), fs(descriptor.fragment.entry);
        char text[1024] = {};
        const auto pixels = fs.empty() ? std::span<const uint8_t>{} : library;
        require(!gfx_translate_air(library.data(), library.size(), pixels.data(), pixels.size(), vs.c_str(),
                                   fs.empty() ? nullptr : fs.c_str(), &air, consume, this, text, sizeof(text)),
                error ? error : text);
        const auto own = [](const ir3_shader_variant* variant, bool is_fragment) {
            nir_shader* nir = nir_shader_clone(nullptr, variant->shader->nir);
            Rewrite state{.fragment = is_fragment};
            nir_shader_intrinsics_pass(nir, rewrite, nir_metadata_none, &state);
            nir_foreach_function_impl(impl, nir)
                nir_index_ssa_defs(impl);
            return nir;
        };
        vertex = own(gfx_vertex(native, 0), false);
        if (!fs.empty())
            fragment = own(gfx_fragment(native), true);
    }
    ~Shaders()
    {
        ralloc_free(vertex);
        ralloc_free(fragment);
        if (native)
            gfx_free_native(native);
    }
};

// ---- The memory behind a pass -------------------------------------------------------------------------------

struct Plane {
    uint32_t samples = 1;
    std::vector<rop::SimPixel> pixels;
    rop::SimPixel& at(uint32_t x, uint32_t y, uint32_t sample, uint32_t width) { return pixels[(size_t(y) * width + x) * samples + sample]; }
};

float encoded(float linear) { return float(scenes::encode_srgb(linear)); }
float decoded(float code) { return code <= 0.04045f ? code / 12.92f : std::pow((code + 0.055f) / 1.055f, 2.4f); }

template<class Map, class Key>
auto& named(Map& map, const Key& key, const std::string& what)
{
    const auto found = map.find(key);
    require(found != map.end(), what);
    return found->second;
}

class Model {
public:
    Model(const scenes::Scene& scene, std::span<const uint8_t> library, Mode mode)
        : scene_(scene), library_(library), mode_(mode), io_(std::make_shared<IovaMap>(std::make_shared<test::GraphicsMock>())),
          engine_(io_, render_aperture)
    {
    }

    unsigned run()
    {
        const size_t area = size_t(scene_.width) * scene_.height;
        const auto surface = [&](scenes::Format format, uint32_t samples, bool tiled) {
            const auto metal = tex::metal_format_info(uint32_t(format)).format;
            const auto layout = tex::TextureLayout::create({.format = metal, .mode = tiled ? tex::LayoutMode::tiled : tex::LayoutMode::linear,
                                                            .width = scene_.width, .height = scene_.height, .samples = samples});
            Surface result{.storage = {engine_.allocate(layout.size_bytes())}, .row_pitch = uint32_t(layout.mips()[0].row_pitch), .tiled = tiled};
            memory_[result.storage.buffer.gpu_address()] = {samples, std::vector<rop::SimPixel>(area * samples)};
            return result;
        };
        Surface color, image, depth, stencil;
        if (scene_.color) {
            color = surface(scene_.color, scene_.samples, true);
            image = scene_.samples > 1 ? surface(scene_.color, 1, false) : color;
        }
        if (scene_.depth)
            depth = surface(scene_.depth, scene_.samples, true);
        if (scene_.stencil)
            stencil = surface(scenes::stencil8, scene_.samples, true);
        stored_ = engine_.allocate(std::max<size_t>(scene_.stored.size() * 4, 4096));
        std::memset(stored_.contents().data(), 0, stored_.size());

        for (const auto& pass : scene_.passes) {
            RenderPass out{.width = scene_.width, .height = scene_.height, .samples = scene_.samples, .mode = mode_};
            const auto action = [](scenes::Load load) { return tiler::LoadAction(load); };
            if (scene_.color) {
                out.colors[0] = Attachment{.format = rop::PixelFormat(scene_.color), .load = action(pass.color_load),
                    .store = tiler::StoreAction(pass.color_store), .backing = color,
                    .clear = rop::pack_clear(tex::metal_format_info(scene_.color).format, {scene_.clear_color[0], scene_.clear_color[1],
                                                                                     scene_.clear_color[2], scene_.clear_color[3]})};
                if (pass.color_store >= scenes::resolve)
                    out.colors[0]->resolve = image;
            }
            if (scene_.depth) {
                const auto bits = scene_.depth == scenes::depth16 ? rop::pack_depth_unorm(scene_.clear_depth, 16)
                                                                 : std::bit_cast<uint32_t>(scene_.clear_depth);
                out.depth = Attachment{.format = rop::PixelFormat(scene_.depth), .load = action(pass.depth_load),
                                       .store = tiler::StoreAction(pass.depth_store), .backing = depth, .clear = {bits}};
            }
            if (scene_.stencil)
                out.stencil = Attachment{.format = rop::PixelFormat::Stencil8, .load = action(pass.stencil_load),
                                         .store = tiler::StoreAction(pass.stencil_store), .backing = stencil, .clear = {scene_.clear_stencil}};
            RenderEncoder encoder(out);
            shaders_.clear();
            for (const auto& draw : pass.draws)
                add(encoder, draw);
            const auto commands = engine_.encode(encoder);
            require(commands.streams().size() == 1 && engine_.submit(commands) != 0, "one job a pass");
            follow(commands.streams().front());
        }
        return image.storage.buffer.gpu_address() && scene_.color ? compare(memory_.at(image.storage.buffer.gpu_address())) + stores()
                                                                  : stores();
    }

private:
    void add(RenderEncoder& encoder, const scenes::Draw& draw)
    {
        PipelineDescriptor descriptor{.vertex = {library_, draw.vertex}};
        if (draw.fragment)
            descriptor.fragment = {library_, draw.fragment};
        descriptor.formats.samples = scene_.samples;
        descriptor.formats.color_formats[0] = scene_.color;
        descriptor.formats.depth_format = scene_.depth;
        if (scene_.stencil)
            descriptor.stencil_format = rop::PixelFormat::Stencil8;
        descriptor.formats.rasterizer_discard = !draw.rasterizes;
        encoder.set_pipeline(engine_.create_render_pipeline(descriptor));
        shaders_.push_back(std::make_unique<Shaders>(library_, descriptor));

        auto& state = encoder.state();
        const auto face = [&](const scenes::Face& f) {
            return rop::StencilDescriptor{rop::CompareFunction(f.compare), rop::StencilOperation(f.stencil_fail),
                                          rop::StencilOperation(f.depth_fail), rop::StencilOperation(f.pass), f.read_mask, f.write_mask};
        };
        state.depth_stencil = {draw.depth_write, rop::CompareFunction(draw.depth), draw.stencil, draw.stencil, face(draw.front), face(draw.back)};
        state.stencil_reference = draw.front_reference, state.back_stencil_reference = draw.back_reference;
        state.rasterizer.cull_mode = rop::CullMode(draw.cull);
        state.rasterizer.front_face_winding = rop::Winding(draw.winding);
        const auto bytes = [&](const void* data, size_t size) {
            auto result = engine_.allocate(size);
            std::memcpy(result.contents().data(), data, size);
            return result;
        };
        encoder.vertex().buffers[0] = {bytes(draw.corners.data(), draw.corners.size() * sizeof(scenes::Corner))};
        encoder.vertex().buffers[1] = encoder.fragment().buffers[1] = {stored_};
        vfd::Draw command{.primitive = draw.primitive == scenes::strip ? vfd::PrimitiveType::TriangleStrip : vfd::PrimitiveType::Triangle, .vertex_count = draw.count, .instance_count = draw.instances,
                          .base_vertex = draw.start, .base_instance = draw.base_instance};
        if (draw.indices.empty()) {
            encoder.draw(command, {}, {}, false, false); // The flags are the front end's.
        } else {
            const std::vector<uint16_t> narrow(draw.indices.begin(), draw.indices.end());
            command.index_type = draw.index_bytes == 2 ? vfd::IndexType::UInt16 : vfd::IndexType::UInt32;
            command.vertex_count = uint32_t(draw.indices.size());
            command.base_vertex = uint32_t(draw.base_vertex);
            encoder.draw(command, {draw.index_bytes == 2 ? bytes(narrow.data(), narrow.size() * 2) : bytes(draw.indices.data(), draw.indices.size() * 4)},
                         {}, true, false);
        }
    }

    // ---- The primary: attachments and draws in order ----

    void follow(const CommandInfo& frame)
    {
        require(frame.mode == mode_ && frame.binning.empty(), "one tile, no visibility stream");
        gmem_.clear();
        Registers regs;
        bool drawn = false;
        for (const auto& packet : packets(frame.primary)) {
            record(regs, packet);
            if (packet.register_write)
                continue;
            if (packet.id == CP_INDIRECT_BUFFER && !std::exchange(drawn, true))
                draw_all(frame);
            else if (packet.id == CP_EVENT_WRITE7 && (packet.payload[0] & 0xff) == CCU_RESOLVE)
                resolve_event(regs);
            else if (packet.id == CP_BLIT)
                blit(regs);
        }
        require(drawn, "the pass runs its draws");
    }

    static uint32_t word(const Registers& regs, uint32_t at) { return named(regs, at, "register " + std::to_string(at) + " is written"); }
    static uint64_t address(const Registers& regs, uint32_t low) { return word(regs, low) | uint64_t(word(regs, low + 1)) << 32; }
    Plane& image_at(uint64_t base) { return named(memory_, base, "an image is at the address of an attachment"); }
    Plane& tile(uint32_t id)
    {
        auto& plane = gmem_[id];
        if (plane.pixels.empty())
            plane = {scene_.samples, std::vector<rop::SimPixel>(size_t(scene_.width) * scene_.height * scene_.samples)};
        return plane;
    }
    bool srgb() const { return scene_.color == scenes::rgba8_srgb || scene_.color == scenes::bgra8_srgb; }

    void resolve_event(const Registers& regs)
    {
        const uint32_t operation = word(regs, REG_A6XX_RB_RESOLVE_OPERATION), type = operation & 3, id = operation >> A6XX_RB_RESOLVE_OPERATION_BUFFER_ID__SHIFT;
        const uint32_t info = word(regs, REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO);
        const uint64_t base = address(regs, REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_BASE);
        const uint32_t samples = 1u << (info >> 3 & 3);
        if (type == BLIT_EVENT_CLEAR) {
            rop::SimPixel value;
            std::array<uint32_t, 4> words;
            for (unsigned i = 0; i < 4; ++i)
                words[i] = word(regs, REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW0 + i);
            if (id == 8)
                value.depth = scene_.depth == scenes::depth16 ? float(words[0]) / 65535 : std::bit_cast<float>(words[0]);
            else if (id == 9)
                value.stencil = uint8_t(words[0]);
            else
                for (unsigned c = 0; c < 4; ++c) {
                    const float code = float(words[0] >> 8 * c & 0xff) / 255;
                    value.color[c] = scene_.color == scenes::rgba32_float ? std::bit_cast<float>(words[c])
                                     : srgb() && c < 3 ? decoded(code) : code;
                }
            auto& plane = mode_ == Mode::Gmem ? tile(id) : image_at(base);
            std::ranges::fill(plane.pixels, value);
        } else if (type == BLIT_EVENT_LOAD) {
            tile(id) = image_at(base);
        } else {
            auto& to = image_at(base);
            const auto& from = tile(id);
            require(to.samples == samples, "a store has the samples of its image");
            if (samples == from.samples)
                to = from;
            else // Averages the stored codes, whatever they mean (W-261, measured on the tablet).
                average(from, to, false);
        }
    }

    void blit(const Registers& regs)
    {
        auto& to = image_at(address(regs, REG_A6XX_RB_A2D_DEST_BUFFER_BASE));
        const uint64_t source = address(regs, REG_A8XX_TPL1_A2D_SRC_TEXTURE_BASE);
        const auto& from = mode_ == Mode::Gmem ? tile(0) : image_at(source);
        const auto has = [&](const fd_reg_pair& field) { return (word(regs, field.reg) & uint32_t(field.value)) != 0; };
        const bool light = has(TPL1_A2D_SRC_TEXTURE_INFO(A8XX, .srgb = true));
        require(has(TPL1_A2D_SRC_TEXTURE_INFO(A8XX, .samples_average = true)), "the 2D unit averages a colour");
        require(light == bool(word(regs, REG_A6XX_RB_A2D_DEST_BUFFER_INFO) & A6XX_RB_A2D_DEST_BUFFER_INFO_SRGB) &&
                light == has(SP_A2D_OUTPUT_INFO(A8XX, .srgb = true)), "the 2D unit's three sRGB fields agree");
        average(from, to, light);
    }

    void average(const Plane& from, Plane& to, bool light)
    {
        require(to.samples == 1, "a resolve has one sample");
        for (size_t i = 0; i < to.pixels.size(); ++i)
            for (unsigned c = 0; c < 4; ++c) {
                const bool codes = !light && srgb() && c < 3;
                float sum = 0;
                for (unsigned s = 0; s < from.samples; ++s) {
                    const float value = from.pixels[i * from.samples + s].color[c];
                    sum += codes ? encoded(value) : value;
                }
                sum /= float(from.samples);
                to.pixels[i].color[c] = codes ? decoded(sum) : sum;
            }
    }

    // ---- The draws ----

    void draw_all(const CommandInfo& frame)
    {
        const auto registers = draw_registers(frame);
        const auto blocks = patch_blocks(*io_, frame);
        std::vector<Packet> commands;
        for (const auto& packet : packets(frame.rendering))
            if (draw_packet(packet))
                commands.push_back(packet);
        require(commands.size() == shaders_.size() && registers.size() == commands.size() && blocks.size() == commands.size(),
                "a draw packet for each draw");
        for (size_t i = 0; i < commands.size(); ++i)
            draw(*shaders_[i], registers[i], blocks[i], commands[i]);
    }

    struct Vertex {
        model::ModelValues out;
        rop::SimPoint position;
    };

    model::ModelValues execute(const nir_shader* nir, const std::vector<uint32_t>& block, size_t manifest, const model::ModelValues& inputs)
    {
        const auto memory = named_memory(*io_, manifest, block);
        model::Invocation run{.nir = nir, .block = block, .memory = memory, .inputs = inputs};
        run.execute();
        for (unsigned i = 0; run.run.outputs.contains({key_stores + i, 0}) || i < 8; ++i) {
            const auto low = run.run.outputs.find({key_stores + i, 0});
            if (low == run.run.outputs.end())
                continue;
            const uint64_t at = low->second | uint64_t(run.run.outputs.at({key_stores + i, 1})) << 32;
            const uint64_t offset = at - stored_.gpu_address();
            require(offset + 4 <= stored_.size(), "a store lands in the bound buffer");
            std::memcpy(stored_.contents().data() + offset, &run.run.outputs.at({key_stores + i, 2}), 4);
        }
        return std::move(run.run.outputs);
    }

    void draw(const Shaders& shaders, const Registers& regs, const PatchBlocks& blocks, const Packet& packet)
    {
        require(packet.id == CP_DRAW_INDX_OFFSET, "a direct draw");
        const auto state = raster(regs);
        const auto fetching = fetch(regs);
        const uint32_t initiator = packet.payload[0], topology = initiator & 0x3f, instances = packet.payload[1], count = packet.payload[2];
        const bool indexed = (initiator >> 6 & 3) == DI_SRC_SEL_DMA;
        const uint32_t index_bytes = indexed ? 1u << (initiator >> 10 & 3) : 0;
        const uint64_t index_base = indexed ? packet.payload[4] | uint64_t(packet.payload[5]) << 32 : 0;
        require(topology == DI_PT_TRILIST || topology == DI_PT_TRISTRIP, "triangles");
        const auto& vertex_block = named(blocks.blocks, SB6_VS_SHADER, "the vertex stage has its driver block");
        for (uint32_t instance = 0; instance < instances; ++instance) {
            std::vector<Vertex> run;
            uint32_t primitive = 0;
            const auto take = [&](uint32_t a, uint32_t b, uint32_t c) {
                triangle(shaders, regs, state, blocks, {&run[a], &run[b], &run[c]}, fetching.pc_cntl & 2 ? 2 : 0, primitive++);
            };
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t index = i;
                if (indexed) {
                    const auto* at = io_->host(index_base + uint64_t(packet.payload[3] + i) * index_bytes, index_bytes);
                    require(at && packet.payload[3] + i < packet.payload[6], "an index inside its buffer");
                    index = 0;
                    std::memcpy(&index, at, index_bytes);
                    if ((fetching.pc_cntl & 1) && index == fetching.restart_index) {
                        run.clear();
                        continue;
                    }
                }
                vfd::FetchRecord fetched;
                std::string error;
                require(vfd::simulate_vertex_fetch(fetching, {}, index, instance, &fetched, &error), error);
                const model::ModelValues inputs{{{key_vertex_id, 0}, fetched.vertex_id}, {{key_instance_id, 0}, fetched.instance_id},
                                                {{key_first_vertex, 0}, fetching.index_offset}, {{key_base_instance, 0}, fetching.instance_start_offset}};
                Vertex vertex{execute(shaders.vertex, vertex_block, blocks.manifest, inputs), {}};
                if (vertex.out.contains({VARYING_SLOT_POS, 0})) {
                    const auto p = [&](unsigned c) { return double(std::bit_cast<float>(vertex.out.at({VARYING_SLOT_POS, c}))); };
                    vertex.position = {p(0), p(1), p(2), p(3)};
                } else {
                    require(state.rasterizer_discard, "only a draw that rasterizes nothing has no position");
                }
                run.push_back(std::move(vertex));
                const uint32_t n = uint32_t(run.size());
                if (state.rasterizer_discard)
                    continue;
                if (topology == DI_PT_TRILIST && n == 3) {
                    take(0, 1, 2);
                    run.clear();
                } else if (topology == DI_PT_TRISTRIP && n >= 3) {
                    if (n % 2)
                        take(n - 3, n - 2, n - 1);
                    else
                        take(n - 3, n - 1, n - 2); // The direction of the first.
                }
            }
        }
    }

    void triangle(const Shaders& shaders, const Registers& regs, const rop::RopRegisters& state, const PatchBlocks& blocks,
                  const std::array<const Vertex*, 3>& vertices, unsigned provoking, uint32_t primitive)
    {
        const auto shape = rop::simulate_rop_triangle(state, {vertices[0]->position, vertices[1]->position, vertices[2]->position});
        if (shape.degenerate || shape.culled || shape.discarded)
            return;
        // The rasterizer may start at any corner.
        const unsigned start = (primitive * 7 + 2) % 3;
        std::array<const Vertex*, 3> corner;
        std::array<scenes::Corner, 3> place;
        for (unsigned k = 0; k < 3; ++k) {
            corner[k] = vertices[(start + k) % 3];
            const auto& p = corner[k]->position;
            place[k].position = {float(p.x), float(p.y), float(p.z), float(p.w)};
        }
        const uint32_t samples = 1u << uint32_t(state.samples);
        require(samples == scene_.samples, "the raster samples are the pass's");
        const bool gmem = mode_ == Mode::Gmem;
        Plane* color = !scene_.color ? nullptr : gmem ? &tile(0) : &image_at(address(regs, REG_A6XX_RB_MRT_BASE(0)));
        Plane* depth = !scene_.depth ? nullptr : gmem ? &tile(8) : &image_at(address(regs, REG_A6XX_RB_DEPTH_BUFFER_BASE));
        Plane* stencil = !scene_.stencil ? nullptr : gmem ? &tile(9) : &image_at(address(regs, REG_A6XX_RB_STENCIL_BUFFER_BASE));

        const auto found = blocks.blocks.find(SB6_FS_SHADER); // None for a function without bindings.
        const auto fragment_block = found == blocks.blocks.end() ? std::vector<uint32_t>{} : found->second;
        model::ModelValues inputs{{{key_front_face, 0}, shape.front_facing ? ~0u : 0u}};
        for (unsigned k = 0; k <= corner_first; ++k)
            for (const auto& [at, bits] : (k == corner_first ? vertices[provoking] : corner[k])->out)
                inputs[{at.first + k * corner_step, at.second}] = bits;
        inputs[{VARYING_SLOT_PRIMITIVE_ID + corner_first * corner_step, 0}] = primitive;
        const auto put = [&](unsigned key, std::initializer_list<double> values) {
            unsigned c = 0;
            for (const double value : values)
                inputs[{key, c++}] = std::bit_cast<uint32_t>(float(value));
        };
        const auto weights = [&](scenes::Place at, unsigned key, unsigned linear) {
            // Outside, too: a pixel's centre may be while a sample is not.
            const std::array p{scenes::pixel(place[0], scene_.width, scene_.height), scenes::pixel(place[1], scene_.width, scene_.height),
                               scenes::pixel(place[2], scene_.width, scene_.height)};
            const double area = scenes::turn(p[0], p[1], p[2]);
            std::array<double, 3> flat, deep;
            double sum = 0;
            for (unsigned k = 0; k < 3; ++k) {
                flat[k] = scenes::turn(p[(k + 1) % 3], p[(k + 2) % 3], at) / area;
                sum += deep[k] = flat[k] / place[k].position[3];
            }
            put(linear, {flat[1], flat[2]});
            put(key, {deep[1] / sum, deep[2] / sum});
            return std::array{flat[0] * place[0].position[2] / place[0].position[3] + flat[1] * place[1].position[2] / place[1].position[3] +
                                  flat[2] * place[2].position[2] / place[2].position[3], sum};
        };
        const bool per_sample = shaders.fragment && gfx_fragment(shaders.native)->sample_shading;
        for (uint32_t y = 0; y < scene_.height; ++y)
            for (uint32_t x = 0; x < scene_.width; ++x) {
                std::array<bool, 8> covered{};
                bool any = false;
                for (uint32_t s = 0; s < samples; ++s) {
                    std::array<double, 3> unused;
                    any |= covered[s] = scenes::weights(place, scene_.width, scene_.height, scenes::sample(x, y, s, samples), false, unused);
                }
                if (!any)
                    continue;
                model::ModelValues result;
                for (uint32_t s = 0; s < samples; ++s) {
                    if (!covered[s])
                        continue;
                    const auto here = scenes::sample(x, y, s, samples);
                    if (shaders.fragment && (result.empty() || per_sample)) {
                        const auto shaded = per_sample ? here : scenes::Place{x + .5, y + .5};
                        const auto [z, w] = weights({x + .5, y + .5}, key_pixel, key_pixel_linear);
                        weights(shaded, key_sample, key_sample_linear);
                        weights({x + .5, y + .5}, key_centroid, key_centroid_linear);
                        put(key_frag_coord, {shaded.x, shaded.y, z, w});
                        inputs[{key_sample_id, 0}] = s;
                        result = execute(shaders.fragment, fragment_block, blocks.manifest, inputs);
                    }
                    const auto out = [&](unsigned slot, unsigned c, float missing) {
                        const auto found = result.find({slot, c});
                        return found == result.end() ? missing : std::bit_cast<float>(found->second);
                    };
                    const double linear = weights(here, key_sample, key_sample_linear)[0];
                    rop::SimFragment fragment{.position = {here.x / scene_.width * 2 - 1, 1 - here.y / scene_.height * 2, linear, 1},
                                              .sample = s, .front_facing = shape.front_facing};
                    fragment.position.z = out(FRAG_RESULT_DEPTH, 0, float(linear));
                    const unsigned base = result.contains({FRAG_RESULT_DATA0, 0}) ? FRAG_RESULT_DATA0 : FRAG_RESULT_COLOR;
                    for (unsigned c = 0; c < 4; ++c)
                        fragment.source[c] = out(base, c, 0);
                    const auto mask = result.find({FRAG_RESULT_SAMPLE_MASK, 0});
                    const auto killed = result.find({key_killed, 0});
                    const bool alive = (killed == result.end() || !killed->second) && (mask == result.end() || (mask->second >> s & 1));
                    // Early tests write before the function can discard.
                    const bool early = state.depth_mode == rop::HwDepthMode::EarlyZ;
                    fragment.covered = alive || early;
                    rop::SimPixel pixel;
                    if (depth)
                        pixel.depth = depth->at(x, y, s, scene_.width).depth;
                    if (stencil)
                        pixel.stencil = stencil->at(x, y, s, scene_.width).stencil;
                    if (color)
                        pixel.color = color->at(x, y, s, scene_.width).color;
                    const rop::SimTarget target{color ? rop::PixelFormat(scene_.color) : rop::PixelFormat::Invalid,
                                                stencil ? rop::PixelFormat::Depth32Float_Stencil8 : rop::PixelFormat(scene_.depth)};
                    const auto after = rop::simulate_rop_pixel(state, target, 0, fragment, pixel);
                    if (depth)
                        depth->at(x, y, s, scene_.width).depth = after.pixel.depth;
                    if (stencil)
                        stencil->at(x, y, s, scene_.width).stencil = after.pixel.stencil;
                    if (color && alive)
                        color->at(x, y, s, scene_.width).color = after.pixel.color;
                }
            }
    }

    // ---- What is left ----

    unsigned compare(Plane& image)
    {
        unsigned wrong = 0;
        for (uint32_t y = 0; y < scene_.height; ++y)
            for (uint32_t x = 0; x < scene_.width; ++x) {
                auto got = image.at(x, y, 0, scene_.width).color;
                for (unsigned c = 0; c < 3 && srgb(); ++c)
                    got[c] = encoded(got[c]);
                const auto want = scene_.image(x, y);
                bool same = true;
                for (unsigned c = 0; c < 4; ++c)
                    same &= got[c] == want[c] || std::fabs(got[c] - want[c]) <= scene_.tolerance;
                if (!same && ++wrong <= 3)
                    std::printf("  %s (%u, %u): %g %g %g %g, expected %g %g %g %g\n", scene_.name.c_str(), x, y, got[0], got[1], got[2],
                                got[3], want[0], want[1], want[2], want[3]);
            }
        return wrong;
    }
    unsigned stores()
    {
        unsigned wrong = 0;
        for (size_t i = 0; i < scene_.stored.size(); ++i) {
            uint32_t word;
            std::memcpy(&word, stored_.contents().data() + 4 * i, 4);
            if (word != scene_.stored[i] && ++wrong <= 3)
                std::printf("  %s word %zu: %u, expected %u\n", scene_.name.c_str(), i, word, scene_.stored[i]);
        }
        return wrong;
    }

    const scenes::Scene& scene_;
    std::span<const uint8_t> library_;
    Mode mode_;
    std::shared_ptr<IovaMap> io_;
    DirectRenderEngine engine_;
    RenderBuffer stored_;
    std::map<uint64_t, Plane> memory_;
    std::map<uint32_t, Plane> gmem_;
    std::vector<std::unique_ptr<Shaders>> shaders_;
};

// Behind the tessellator the evaluation stage is the last one.
bool patch_varyings(std::span<const uint8_t> library)
{
    gfx::Options options{.color_formats = {uint32_t(scenes::rgba32_float)}};
    options.tessellation.max_factor = 16;
    const model::PatchModel patches(library, "infinite_patch_vs", "infinite_fs", options);
    constexpr float infinity = std::numeric_limits<float>::infinity();
    const scenes::Corner corner{{}, {infinity, -infinity}};
    const auto* bytes = reinterpret_cast<const uint8_t*>(&corner);
    const std::array memory{model::ModelMemory{0x10000, {bytes, bytes + sizeof(corner)}}};
    std::vector<uint32_t> block(GFX_ARGUMENT_START);
    block[0] = uint32_t(memory[0].iova), block[2] = sizeof(corner);
    const auto run = patches.domain({}, {.25f, .5f, .25f}, block, memory);
    const std::array want{FLT_MAX, -FLT_MAX, infinity, .5f};
    bool same = true;
    for (unsigned i = 0; i < 4; ++i)
        same &= std::bit_cast<float>(run.outputs.at({VARYING_SLOT_VAR0 + i, 0})) == want[i];
    std::printf("%s infinite varyings of a post-tessellation function\n", same ? "ok  " : "FAIL");
    return same;
}

// The factors a patch is divided by: Metal takes them to the range of the partition mode and up to its next
// step (the tessellator's own rounding, for whole ones), and an edge without a positive factor drops the patch.
bool patch_levels(std::span<const uint8_t> library)
{
    enum { pow2, integer, fractional_odd, fractional_even };
    const auto wanted = [](unsigned mode, float factor) {
        const float least = mode == fractional_even ? 2 : 1, most = mode == fractional_odd ? 15 : 16;
        const float level = factor > least ? std::min(factor, most) : least; // Not a number: the least.
        return mode == pow2 ? std::exp2(std::ceil(std::log2(level))) : mode == integer ? std::ceil(level) : level;
    };
    unsigned wrong = 0;
    for (const unsigned mode : {pow2, integer, fractional_odd, fractional_even}) {
        gfx::Options options{.color_formats = {uint32_t(scenes::rgba32_float)}};
        options.tessellation.max_factor = 16;
        options.tessellation.partition_mode = mode;
        const model::PatchModel patches(library, "infinite_patch_vs", "infinite_fs", options);
        for (const uint16_t half : {0x0000, 0x8000, 0xbc00, 0x7e00, 0x0001, 0x34cd, 0x3c00, 0x4100, 0x4500, 0x4880, 0x4b80, 0x5640, 0x7c00}) {
            for (const bool edge : {true, false}) {
                std::array<uint16_t, 4> factors{0x4200, 0x4200, 0x4200, 0x4200}; // 3
                factors[edge ? 1 : 3] = half;
                const auto* bytes = reinterpret_cast<const uint8_t*>(factors.data());
                const std::array memory{model::ModelMemory{0x10000, {bytes, bytes + sizeof(factors)}}};
                std::vector<uint32_t> block(GFX_ARGUMENT_START);
                block[0] = uint32_t(memory[0].iova), block[2] = sizeof(factors);
                const auto got = patches.hull(0, 0, block, memory);
                const float factor = _mesa_half_to_float(half), level = edge ? got.outer[1] : got.inner[0];
                const bool drops = edge && !(factor > 0);
                const float reached = mode == integer ? std::ceil(level) : level;
                if (drops ? got.outer[0] > 0 && got.outer[1] > 0 && got.outer[2] > 0 : reached != wanted(mode, factor)) {
                    ++wrong;
                    std::printf("  partition mode %u, %s factor %g: %g, expected %g\n", mode, edge ? "edge" : "inside", factor,
                                level, drops ? 0 : wanted(mode, factor));
                }
            }
        }
    }
    std::printf("%s factors of a patch: %u wrong\n", wrong ? "FAIL" : "ok  ", wrong);
    return !wrong;
}

} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        if (argc < 2)
            return std::fprintf(stderr, "usage: draw_images draws.metallib [scene]\n"), 2;
        const auto library = read_file(argv[1]);
        unsigned run = 2, failed = !patch_varyings(library) + !patch_levels(library);
        for (const auto& scene : scenes::all()) {
            if (argc > 2 && scene.name != argv[2])
                continue;
            for (const Mode mode : {Mode::Sysmem, Mode::Gmem}) {
                if (mode == Mode::Gmem && scene.vertex_stores)
                    continue; // The engine never bins one: each tile would store again.
                ++run;
                unsigned wrong = 1;
                std::string why;
                try {
                    wrong = Model(scene, library, mode).run();
                } catch (const std::exception& error) {
                    why = error.what();
                }
                failed += wrong != 0;
                std::printf("%s %s %s%s\n", wrong ? "FAIL" : "ok  ", mode == Mode::Gmem ? "gmem  " : "sysmem", scene.name.c_str(),
                            why.empty() ? wrong ? (": " + std::to_string(wrong) + " wrong").c_str() : "" : (": " + why).c_str());
            }
        }
        std::printf("%u checks, %u wrong\n", run, failed);
        return failed != 0;
    }
}
