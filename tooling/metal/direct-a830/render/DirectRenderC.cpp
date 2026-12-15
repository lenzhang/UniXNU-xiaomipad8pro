/* SPDX-License-Identifier: MIT */
#include "DirectRenderC.h"
#include "DirectRenderEngine.hpp"
#include "DirectMetalBackend.hpp"
#include "../transport.hpp"
#include "NativeAdrenoDirectShared.h"

#include <cstdio>
#include <stdexcept>

using namespace piano::a830;
using namespace piano::a830::render;

struct piano_render_engine { DirectRenderEngine value; };
struct piano_render_buffer { RenderBuffer value; };
struct piano_render_pipeline { RenderPipeline value; };
struct piano_render_encoder { RenderEncoder value; };
struct piano_render_commands { RenderCommands value; };

namespace {
thread_local std::array<char, 1024> error{};

int failure(int status, const char* message) noexcept
{
    std::snprintf(error.data(), error.size(), "%s", message);
    return status;
}

template<class Fn>
int result(Fn&& fn) noexcept
{
    error[0] = '\0';
    try {
        fn();
        return PIANO_RENDER_OK;
    } catch (const std::invalid_argument& e) {
        return failure(PIANO_RENDER_INVALID, e.what());
    } catch (const std::out_of_range& e) {
        return failure(PIANO_RENDER_INVALID, e.what());
    } catch (const std::bad_alloc& e) {
        return failure(PIANO_RENDER_OUT_OF_MEMORY, e.what());
    } catch (const std::exception& e) {
        return failure(PIANO_RENDER_FAILED, e.what());
    } catch (...) {
        return failure(PIANO_RENDER_FAILED, "unexpected render error");
    }
}

template<class T>
T& ref(T* pointer)
{
    if (!pointer)
        throw std::invalid_argument("missing direct render argument");
    return *pointer;
}

template<class T, class Fn>
int create(T** output, Fn&& fn) noexcept
{
    return result([&] {
        ref(output) = nullptr;
        *output = fn();
    });
}

BufferView view(piano_render_view input)
{
    return {input.buffer ? input.buffer->value : RenderBuffer{}, input.offset, input.length};
}

Surface surface(const piano_render_surface& input)
{
    Surface result{view(input.memory), input.row_pitch, input.layer_stride, bool(input.tiled)};
    if (input.flags.buffer)
        result.flags = SurfaceFlags{view(input.flags), input.flag_row_pitch, input.flag_layer_stride};
    return result;
}

std::optional<Attachment> attachment(const piano_render_attachment& input)
{
    if (!input.format)
        return std::nullopt;
    if (input.load > 2 || input.store > 3 || input.format > UINT16_MAX)
        throw std::invalid_argument("unrepresentable Metal attachment state");
    return Attachment{rop::from_metal(input.format), tiler::LoadAction(input.load),
                      tiler::StoreAction(input.store), surface(input.backing), surface(input.resolve),
                      {input.clear[0], input.clear[1], input.clear[2], input.clear[3]},
                      uint8_t(input.clear_mask ? input.clear_mask : 15)};
}

gfx::ShaderSource source(const piano_render_shader& input)
{
    if (!input.bytes || !input.length || !input.entry)
        throw std::invalid_argument("missing Metal shader or entrypoint");
    return {{static_cast<const uint8_t*>(input.bytes), input.length}, input.entry};
}

std::vector<FunctionConstant> constants(const piano_render_shader& input)
{
    if (input.constant_count && !input.constants)
        throw std::invalid_argument("missing Metal function constants");
    std::vector<FunctionConstant> result;
    for (size_t i = 0; i < input.constant_count; ++i) {
        const auto& item = input.constants[i];
        if (!item.bytes || !item.length)
            throw std::invalid_argument("missing Metal function constant bytes");
        result.push_back({item.index, item.metal_data_type,
                          {static_cast<const std::byte*>(item.bytes), item.length},
                          item.name ? item.name : ""});
    }
    return result;
}

StageResources& stage(piano_render_encoder* encoder, uint32_t id)
{
    auto& value = ref(encoder).value;
    if (id > PIANO_RENDER_FRAGMENT)
        throw std::invalid_argument("invalid direct render stage");
    return id == PIANO_RENDER_VERTEX ? value.vertex() : value.fragment();
}

tex::Format texture_format(uint32_t format)
{
    return tex::format_info(tex::Format(format)).format;
}

struct TransportBridge {
    explicit TransportBridge(const piano_render_transport& table) : callbacks(table)
    {
        if (callbacks.retain)
            callbacks.retain(callbacks.context);
    }
    ~TransportBridge()
    {
        if (callbacks.release)
            callbacks.release(callbacks.context);
    }

    piano_render_transport callbacks;
};

rop::StencilDescriptor stencil(const piano_render_stencil& state)
{
    return {rop::CompareFunction(state.compare), rop::StencilOperation(state.stencil_fail),
            rop::StencilOperation(state.depth_fail), rop::StencilOperation(state.depth_pass),
            state.read_mask, state.write_mask};
}

} // namespace

MetalBackend::MetalBackend(mach_port_t service)
    : transport(a830::detail::open_plugin_iokit(service))
{
    NativeAdrenoAbiDeviceInfo info{};
    IovaWindow upper{};
    if (transport->query(NativeAdrenoMethodGetDeviceInfo, info) != kIOReturnSuccess ||
        !native_adreno_direct_partition(info.va_start, info.va_size, 4096, &upper.base, &upper.bytes))
        throw std::runtime_error("cannot partition the shared PianoA830 IOVA window");
    compute = std::make_unique<Engine>(transport, upper);
    render = new piano_render_engine{DirectRenderEngine(transport, {info.va_start, upper.base - info.va_start})};
}

MetalBackend::~MetalBackend() { piano_render_engine_destroy(render); }

RenderBuffer piano::a830::render::unwrap(const piano_render_buffer* buffer)
{
    return buffer ? buffer->value : RenderBuffer{};
}

piano_render_buffer* piano::a830::render::wrap(RenderBuffer buffer)
{
    return new piano_render_buffer{std::move(buffer)};
}

DirectRenderEngine& piano::a830::render::unwrap(piano_render_engine* engine) { return ref(engine).value; }

int piano_render_enabled(void) { return enabled(); }
const char* piano_render_last_error(void) { return error.data(); }

void piano_render_pipeline_defaults(piano_render_pipeline_desc* desc)
{
    if (!desc)
        return;
    *desc = {};
    desc->samples = 1;
    desc->sample_mask = 0xffff;
    for (auto& layout : desc->layouts) {
        layout.step_function = 1;
        layout.step_rate = 1;
    }
    for (auto& blend : desc->blend)
        blend = {0, 0xf, 0, 0, 4, 5, 1, 0};
}

void piano_render_pass_defaults(piano_render_pass_desc* desc)
{
    if (desc) {
        *desc = {};
        desc->layers = 1;
        desc->samples = 1;
    }
}

int piano_render_engine_create(uint32_t connection, uint64_t iova_base, uint64_t iova_bytes,
                               piano_render_engine** out)
{
    return create(out, [&] {
        if (!connection || !iova_bytes)
            throw std::invalid_argument("render requires an open connection and a reserved IOVA aperture");
        return new piano_render_engine{DirectRenderEngine(connection, {iova_base, iova_bytes})};
    });
}

int piano_render_engine_create_with_transport(const piano_render_transport* raw,
                                              uint64_t iova_base, uint64_t iova_bytes,
                                              piano_render_engine** out)
{
    return create(out, [&] {
        const auto& input = ref(raw);
        if (!input.call || !input.map_cpu || !input.unmap_cpu || !iova_bytes ||
            bool(input.retain) != bool(input.release))
            throw std::invalid_argument("incomplete render transport or IOVA aperture");
        auto bridge = std::make_shared<TransportBridge>(input);
        SharedTransport transport{
            .context = bridge.get(),
            .call = [](void* context, unsigned method, const void* in, size_t bytes, void* out, size_t* used) {
                const auto& c = static_cast<TransportBridge*>(context)->callbacks;
                return c.call(c.context, method, in, bytes, out, used);
            },
            .map_cpu = [](void* context, unsigned token, bool coherent, uintptr_t* address, size_t* bytes) {
                const auto& c = static_cast<TransportBridge*>(context)->callbacks;
                return c.map_cpu(c.context, token, coherent, address, bytes);
            },
            .unmap_cpu = [](void* context, unsigned token, uintptr_t address) {
                const auto& c = static_cast<TransportBridge*>(context)->callbacks;
                return c.unmap_cpu(c.context, token, address);
            },
            .lifetime = bridge,
        };
        return new piano_render_engine{DirectRenderEngine(std::move(transport), {iova_base, iova_bytes})};
    });
}

void piano_render_engine_destroy(piano_render_engine* engine) { delete engine; }

int piano_render_buffer_allocate(piano_render_engine* engine, size_t bytes, piano_render_buffer** out)
{
    return create(out, [&] { return new piano_render_buffer{ref(engine).value.allocate(bytes)}; });
}

int piano_render_buffer_import(piano_render_engine* engine, void* pages, size_t bytes, uint8_t read_only,
                               uint64_t cpu_tag, void* owner, void (*retain)(void*),
                               void (*release)(void*), piano_render_buffer** out)
{
    return create(out, [&] {
        if (!pages || !bytes || !owner || !retain || !release)
            throw std::invalid_argument("render import requires pages and lifetime callbacks");
        auto& device = ref(engine).value;
        retain(owner);
        std::shared_ptr<const void> lifetime(owner, [release](const void* value) {
            release(const_cast<void*>(value));
        });
        return new piano_render_buffer{device.import({static_cast<std::byte*>(pages), bytes},
                                                    std::move(lifetime), read_only != 0, cpu_tag)};
    });
}

void* piano_render_buffer_contents(piano_render_buffer* buffer)
{
    return buffer ? buffer->value.contents().data() : nullptr;
}

void piano_render_buffer_destroy(piano_render_buffer* buffer) { delete buffer; }

int piano_render_pipeline_create(piano_render_engine* engine, const piano_render_pipeline_desc* raw,
                                 piano_render_pipeline** out)
{
    return create_linked_pipeline(engine, raw, out, {}, {});
}

int piano::a830::render::create_linked_pipeline(piano_render_engine* engine,
    const piano_render_pipeline_desc* raw, piano_render_pipeline** out,
    std::span<const LinkedAirFunction> vertex, std::span<const LinkedAirFunction> fragment)
{
    return create(out, [&] {
        const auto& desc = ref(raw);
        PipelineDescriptor descriptor;
        descriptor.vertex_links = vertex;
        descriptor.fragment_links = fragment;
        descriptor.vertex = source(desc.vertex);
        descriptor.fragment = source(desc.fragment);
        auto vs = constants(desc.vertex), fs = constants(desc.fragment);
        descriptor.vertex_constants = vs;
        descriptor.fragment_constants = fs;
        descriptor.formats.samples = desc.samples;
        descriptor.formats.depth_format = desc.depth_format;
        descriptor.blend.alpha_to_coverage = desc.alpha_to_coverage;
        descriptor.blend.alpha_to_one = desc.alpha_to_one;
        descriptor.blend.sample_mask = desc.sample_mask;
        for (size_t i = 0; i < descriptor.formats.color_formats.size(); ++i) {
            descriptor.formats.color_formats[i] = desc.color_formats[i];
            const auto& b = desc.blend[i];
            descriptor.blend.attachments[i] = {
                bool(b.enabled), rop::BlendOperation(b.rgb_operation), rop::BlendOperation(b.alpha_operation),
                rop::BlendFactor(b.source_rgb), rop::BlendFactor(b.destination_rgb),
                rop::BlendFactor(b.source_alpha), rop::BlendFactor(b.destination_alpha), b.write_mask};
        }
        for (size_t i = 0; i < descriptor.attributes.size(); ++i) {
            const auto& a = desc.attributes[i];
            const auto& l = desc.layouts[i];
            if (a.format > UINT8_MAX || l.step_function > UINT8_MAX)
                throw std::invalid_argument("unrepresentable Metal vertex format or step function");
            descriptor.attributes[i] = {vfd::VertexFormat(a.format), a.offset, a.buffer_index};
            descriptor.layouts[i] = {l.stride, vfd::StepFunction(l.step_function), l.step_rate};
        }
        return new piano_render_pipeline{ref(engine).value.create_render_pipeline(descriptor)};
    });
}

void piano_render_pipeline_destroy(piano_render_pipeline* pipeline) { delete pipeline; }

int piano_render_begin(const piano_render_pass_desc* raw, piano_render_encoder** out)
{
    return create(out, [&] {
        const auto& desc = ref(raw);
        if (desc.mode > PIANO_RENDER_GMEM)
            throw std::invalid_argument("invalid direct render mode");
        RenderPass pass{.width = desc.width, .height = desc.height, .layers = desc.layers,
                        .samples = desc.samples, .mode = Mode(desc.mode),
                        .latency_sensitive = bool(desc.latency_sensitive),
                        .prefer_gmem = bool(desc.prefer_gmem)};
        if (desc.has_render_area)
            pass.render_area = tiler::Rect{desc.x, desc.y, desc.area_width, desc.area_height};
        for (size_t i = 0; i < pass.colors.size(); ++i)
            pass.colors[i] = attachment(desc.colors[i]);
        pass.depth = attachment(desc.depth);
        pass.stencil = attachment(desc.stencil);
        return new piano_render_encoder{RenderEncoder(std::move(pass))};
    });
}

void piano_render_encoder_destroy(piano_render_encoder* encoder) { delete encoder; }

int piano_render_set_pipeline(piano_render_encoder* encoder, const piano_render_pipeline* pipeline)
{
    return result([&] { ref(encoder).value.set_pipeline(ref(pipeline).value); });
}

int piano_render_set_buffer(piano_render_encoder* encoder, uint32_t id, uint32_t slot,
                            piano_render_view buffer)
{
    return result([&] { stage(encoder, id).buffers.at(slot) = view(buffer); });
}

void piano::a830::render::set_indirect_resources(piano_render_encoder* encoder, unsigned id,
                                                std::shared_ptr<const IndirectResources> arguments)
{
    stage(encoder, id).indirect = std::move(arguments);
}

int piano_render_set_texture(piano_render_encoder* encoder, uint32_t id, uint32_t slot,
                             const piano_render_texture_desc* desc)
{
    return result([&] {
        auto& texture = stage(encoder, id).textures.at(slot);
        if (!desc) {
            texture.reset();
            return;
        }
        if (desc->mode > 2)
            throw std::invalid_argument("invalid direct texture layout mode");
        tex::TextureSpec spec{.format = texture_format(desc->format),
            .type = desc->type ? tex::TextureType(desc->type - 1) :
                    (desc->layers > 1 ? tex::TextureType::d2_array : tex::TextureType::d2),
            .mode = tex::LayoutMode(desc->mode), .width = desc->width, .height = desc->height,
            .depth = desc->depth ? desc->depth : 1, .layers = desc->layers, .mip_levels = desc->levels, .samples = desc->samples};
        if (desc->row_pitch || spec.type == tex::TextureType::buffer)
            spec.linear_import = tex::LinearImport{desc->row_pitch, desc->plane_offset};
        tex::TextureView region{.base_mip = desc->base_mip,
            .mip_count = desc->mip_count ? desc->mip_count : tex::remaining,
            .base_layer = desc->base_layer,
            .layer_count = desc->layer_count ? desc->layer_count : tex::remaining};
        texture = SampledTexture{view(desc->memory), tex::TextureLayout::create(spec), region, desc->format_word};
    });
}

int piano_render_set_texel_buffer(piano_render_encoder* encoder, uint32_t id, uint32_t slot,
                                  const piano_render_texel_buffer_desc* desc)
{
    return result([&] {
        auto& resource = stage(encoder, id).textures.at(slot);
        if (!desc) {
            resource.reset();
            return;
        }
        resource = SampledTexelBuffer{view(desc->memory),
            {.format = texture_format(desc->format), .offset = desc->offset,
             .element_count = desc->element_count,
             .structure_texels = desc->structure_texels ? desc->structure_texels : 1},
            desc->format_word};
    });
}

int piano_render_set_sampler(piano_render_encoder* encoder, uint32_t id, uint32_t slot,
                             const piano_render_sampler_desc* desc)
{
    return result([&] {
        auto& resources = stage(encoder, id);
        auto& sampler = resources.samplers.at(slot);
        if (!desc) {
            sampler.reset();
            resources.sampler_words[slot] = 0;
            return;
        }
        sampler = tex::SamplerSpec{.min_filter = tex::Filter(desc->min_filter),
            .mag_filter = tex::Filter(desc->mag_filter), .mip_filter = tex::MipFilter(desc->mip_filter),
            .s = tex::AddressMode(desc->s), .t = tex::AddressMode(desc->t), .r = tex::AddressMode(desc->r),
            .max_anisotropy = desc->max_anisotropy, .depth_compare = tex::Compare(desc->depth_compare),
            .min_lod = desc->min_lod, .max_lod = desc->max_lod, .lod_bias = desc->lod_bias,
            .normalized_coordinates = bool(desc->normalized_coordinates)};
        resources.sampler_words[slot] = desc->runtime_word;
    });
}

int piano_render_set_viewport(piano_render_encoder* encoder, double x, double y, double width, double height,
                              double znear, double zfar)
{
    return result([&] { ref(encoder).value.state().viewport = rop::Viewport{x, y, width, height, znear, zfar}; });
}

int piano_render_set_scissor(piano_render_encoder* encoder, int32_t x, int32_t y, int32_t width, int32_t height)
{
    return result([&] { ref(encoder).value.state().scissor = rop::ScissorRect{x, y, width, height}; });
}

int piano_render_set_stencil_reference(piano_render_encoder* encoder, uint8_t front, uint8_t back)
{
    return result([&] {
        auto& state = ref(encoder).value.state();
        state.stencil_reference = front;
        state.back_stencil_reference = back;
    });
}

int piano_render_set_blend_color(piano_render_encoder* encoder, float r, float g, float b, float a)
{
    return result([&] { ref(encoder).value.state().blend_color = {r, g, b, a}; });
}

int piano_render_set_depth_stencil(piano_render_encoder* encoder, const piano_render_depth_stencil* raw)
{
    return result([&] {
        const auto& desc = ref(raw);
        ref(encoder).value.state().depth_stencil = {
            bool(desc.depth_write), rop::CompareFunction(desc.depth_compare),
            bool(desc.has_front), bool(desc.has_back), stencil(desc.front), stencil(desc.back)};
    });
}

int piano_render_set_rasterizer(piano_render_encoder* encoder, const piano_render_rasterizer* raw)
{
    return result([&] {
        const auto& desc = ref(raw);
        ref(encoder).value.state().rasterizer = {
            .cull_mode = rop::CullMode(desc.cull_mode), .front_face_winding = rop::Winding(desc.winding),
            .triangle_fill_mode = rop::TriangleFillMode(desc.triangle_fill_mode),
            .depth_clip_mode = rop::DepthClipMode(desc.depth_clip_mode),
            .depth_bias_enabled = desc.depth_bias != 0 || desc.slope_scale != 0,
            .depth_bias = desc.depth_bias, .slope_scale = desc.slope_scale, .clamp = desc.clamp};
    });
}

int piano_render_draw(piano_render_encoder* encoder, const piano_render_draw_desc* raw)
{
    return result([&] {
        const auto& desc = ref(raw);
        if (desc.primitive > 4 || desc.index_type > 2)
            throw std::invalid_argument("invalid direct render primitive or index type");
        ref(encoder).value.draw({.indirect = desc.indirect.buffer != nullptr,
            .primitive = vfd::PrimitiveType(desc.primitive), .index_type = vfd::IndexType(desc.index_type),
            .vertex_count = desc.count, .instance_count = desc.instances, .base_vertex = desc.base_vertex,
            .base_instance = desc.base_instance, .first_index = desc.first_index,
            .max_index = desc.max_index, .args_offset = desc.args_offset},
            view(desc.indices), view(desc.indirect), desc.primitive_restart, desc.provoking_vertex_last);
    });
}

int piano_render_end(piano_render_engine* engine, const piano_render_encoder* encoder,
                     piano_render_commands** out)
{
    return create(out, [&] {
        return new piano_render_commands{ref(engine).value.encode(ref(encoder).value)};
    });
}

void piano_render_commands_destroy(piano_render_commands* commands) { delete commands; }

int piano_render_submit(piano_render_engine* engine, const piano_render_commands* commands,
                        const piano_render_present_desc* desc, uint64_t* fence)
{
    return result([&] {
        auto& renderer = ref(engine).value;
        if (fence)
            *fence = 0;
        std::optional<PresentRequest> request;
        if (desc) {
            if (!desc->swap)
                throw std::invalid_argument("missing direct render swap callback");
            request = PresentRequest{.source = view(desc->source),
                .surface = {desc->pixel_format, desc->width, desc->height, desc->offset,
                            desc->row_pitch, desc->length, desc->plane_count,
                            present::Layout(desc->layout), bool(desc->half_encoded)},
                .scanout = {desc->scanout_width, desc->scanout_height, desc->scanout_row_pitch, desc->scanout_length},
                .gate = {bool(desc->dpu_reachable), bool(desc->lossless_plane0), bool(desc->fetch_opaque),
                         bool(desc->lease_acquired), bool(desc->generation_verified)},
                .swap = [desc](const present::Plan& plan, uint64_t render_fence, const BufferView& source) {
                    const auto& d = plan.dispatch;
                    if (desc->swap(desc->context, uint32_t(plan.action), render_fence,
                                   source.buffer.gpu_address() + source.offset + desc->offset,
                                   d.params.src_stride_bytes, d.params.dst_stride_bytes,
                                   d.groups[0], d.groups[1], d.threads[0], d.threads[1]))
                        throw std::runtime_error("direct render swap failed");
                }};
        }
        const uint64_t completed = renderer.submit(ref(commands).value, request ? &*request : nullptr);
        if (fence)
            *fence = completed;
    });
}
