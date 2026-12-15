/* SPDX-License-Identifier: MIT */
#include "DirectBuildTag.h"
#include "NativeAdrenoDirectShared.h"
#include "DirectRenderTransport.hpp"
#include "../gfx/DirectGraphicsXR.h"
#include "DirectScanoutPresenter.hpp"
#include "../blit/DirectBlitPm4.hpp"
#include "../pm4.hpp"
#include "../sysmem/DirectSysmemPass.hpp"
#include "../tiler/GmemPass.hpp"

#include "../AirInput.hpp"
#include "../RegisterPack.hpp"
#include "fdl/freedreno_layout.h"
#include "freedreno_dev_info.h"
#include "adreno_pm4.xml.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <ranges>
#include <stdexcept>

extern "C" bool piano_render_gfx_specialize(
    const piano_direct_function_constant*, size_t, const piano_direct_function_constant*, size_t,
    const piano_direct_linked_function*, size_t, const piano_direct_linked_function*, size_t);
extern "C" void piano_render_gfx_clear_specialization();

namespace piano::a830::render {
namespace detail {

struct Pipeline {
    std::shared_ptr<const gfx::DirectGraphicsPipeline> shaders;
    DirectShaderKey key;
    gfx::Options formats;
    std::array<VertexAttribute, vfd::kMaxAttributes> attributes;
    std::array<VertexLayout, vfd::kMaxBindings> layouts;
    rop::BlendState blend;
};

const Pipeline& Commands::pipeline(const RenderPipeline& handle) const
{
    if (!handle.pipeline_)
        throw std::invalid_argument("render draw has no pipeline");
    return *handle.pipeline_;
}

} // namespace detail
namespace {

using namespace detail;
constexpr uint32_t read = NativeAdrenoAccessFlagRead;
constexpr uint32_t write = NativeAdrenoAccessFlagWrite;
constexpr uint32_t unused_shader_regid = 0xfc;
constexpr uint32_t ib_limit = sysmem::max_pm4_ib_words;

struct ChunkTooLarge {};

tiler::GpuRange tile_range(gfx::GpuRange view) { return {view.iova, view.bytes}; }

bool overlap(gfx::GpuRange a, gfx::GpuRange b)
{
    return a.bytes && b.bytes && a.iova < b.iova + b.bytes && b.iova < a.iova + a.bytes;
}

bool srgb(rop::PixelFormat format)
{
    return format == rop::PixelFormat::R8Unorm_sRGB || format == rop::PixelFormat::RG8Unorm_sRGB ||
           format == rop::PixelFormat::RGBA8Unorm_sRGB ||
           format == rop::PixelFormat::BGRA8Unorm_sRGB;
}

tiler::Format native_format(rop::PixelFormat format)
{
    using P = rop::PixelFormat;
    using F = tiler::Format;
    switch (format) {
    case P::BGRA8Unorm: case P::BGRA8Unorm_sRGB: return F::BGRA8;
    case P::RGBA8Unorm: case P::RGBA8Unorm_sRGB: return F::RGBA8;
    case P::BGR10A2Unorm: return F::BGR10A2;
    case P::RGBA16Float: return F::RGBA16Float;
    case P::RGBA32Float: return F::RGBA32Float;
    case P::Depth16Unorm: return F::Depth16;
    case P::Depth24Unorm_Stencil8: return F::Depth24Stencil8;
    case P::Depth32Float: case P::Depth32Float_Stencil8: return F::Depth32Float;
    case P::Stencil8: return F::Stencil8;
    default:
        if (tex::format_info(tex::Format(rop::to_metal(format))).color())
            return tiler::color_format(rop::to_metal(format));
        throw std::invalid_argument("attachment format is outside the direct pass builders");
    }
}

auto surfaces(const RenderPass& pass)
{
    std::array<const Attachment*, 10> result{};
    for (unsigned i = 0; i < pass.colors.size(); ++i)
        if (pass.colors[i])
            result[i] = &*pass.colors[i];
    if (pass.depth)
        result[8] = &*pass.depth;
    if (pass.stencil)
        result[9] = &*pass.stencil;
    return result;
}

tiler::Surface native_surface(const Surface& surface)
{
    return {tile_range(range(surface.storage)), surface.row_pitch, surface.layer_stride, surface.tiled};
}

tiler::Attachment native_attachment(const Attachment& attachment, unsigned index)
{
    using namespace tiler::pass_detail;
    if ((attachment.load == tiler::LoadAction::Load || stores(attachment.store)) &&
        !attachment.backing.storage.buffer)
        throw std::invalid_argument("render attachment load/store requires backing storage");
    if ((index == 9 && attachment.backing.flags) ||
        (resolves(attachment.store) && attachment.resolve.flags))
        throw std::invalid_argument("direct stencil and resolve attachments require uncompressed surfaces");
    const auto format = index == 9 && attachment.format == rop::PixelFormat::Depth32Float_Stencil8 ?
        tiler::Format::Stencil8 : native_format(attachment.format);
    return {format, attachment.load, attachment.store,
            native_surface(attachment.backing), native_surface(attachment.resolve), attachment.clear, false, attachment.clear_mask};
}

tiler::Pass native_pass(const RenderPass& pass)
{
    tiler::Pass result{.width = pass.width, .height = pass.height, .layers = pass.layers,
                       .samples = pass.samples, .render_area = pass.render_area};
    for (unsigned i = 0; i < pass.colors.size(); ++i)
        if (pass.colors[i])
            result.colors[i] = native_attachment(*pass.colors[i], i);
    if (pass.depth)
        result.depth = native_attachment(*pass.depth, 8);
    if (pass.stencil)
        result.stencil = native_attachment(*pass.stencil, 9);
    return result;
}

void merge_access(std::vector<Access>& list, Access access)
{
    auto found = std::ranges::find(list, access.allocation, &Access::allocation);
    if (found == list.end())
        list.push_back(std::move(access));
    else
        found->flags |= access.flags;
}

std::vector<Access> attachment_accesses(const Commands& commands, const RenderPass& pass,
                                        bool gmem, bool has_draws)
{
    std::vector<Access> result;
    for (const auto* attachment : surfaces(pass)) {
        if (!attachment)
            continue;
        using L = tiler::LoadAction;
        using namespace tiler::pass_detail;
        if (attachment->backing.storage.buffer) {
            const bool partial = attachment->format == rop::PixelFormat::Depth24Unorm_Stencil8 &&
                                 attachment->load == L::Clear && (attachment->clear_mask & 3) != 3;
            const bool reads = partial || attachment->load == L::Load || (!gmem && has_draws);
            const bool writes = stores(attachment->store) ||
                (!gmem && (has_draws || attachment->load == L::Clear));
            if (reads || writes) {
                const auto access = (reads ? read : 0) | (writes ? write : 0);
                merge_access(result, commands.access(attachment->backing.storage, access));
                if (!gmem && attachment->backing.flags)
                    merge_access(result, commands.access(attachment->backing.flags->storage, access));
            }
        }
        if (resolves(attachment->store))
            merge_access(result, commands.access(attachment->resolve.storage, write));
    }
    return result;
}

bool overlaps_layers(uint64_t base, uint64_t bytes, uint64_t stride, uint32_t layers,
                     gfx::GpuRange target)
{
    if (!bytes || !layers || !target.bytes)
        return false;
    const uint64_t first = target.iova > base && stride ?
        std::min(uint64_t(layers - 1), (target.iova - base) / stride) : 0;
    const uint64_t slice = base + first * stride;
    return overlap({slice, bytes}, target) ||
           (first + 1 < layers && overlap({slice + stride, bytes}, target));
}

// pack_texture has already validated the selected mip/layer geometry and
// allocation. Test each selected slice, including metadata, for feedback.
// Earlier or later levels of the same allocation may be independent.
bool overlaps_texture(const SampledTexture& texture, gfx::GpuRange target)
{
    if (!target.bytes)
        return false;
    const auto& layout = texture.layout;
    const auto& view = texture.view;
    const auto& spec = layout.spec();
    const auto allocation = range(texture.storage);
    const auto mips = layout.mips().subspan(view.base_mip);
    const auto levels = view.mip_count == tex::remaining ? mips.size() : view.mip_count;
    const auto type = view.type.value_or(spec.type);
    for (size_t i = 0; i < levels; ++i) {
        const auto& mip = mips[i];
        const auto available = (spec.type == tex::TextureType::d3 ? mip.depth : spec.layers) - view.base_layer;
        const auto layers = view.layer_count == tex::remaining || type == tex::TextureType::d3 ?
            available : view.layer_count;
        const auto stride = layout.layer_stride(view.base_mip + uint32_t(i));
        const auto base = allocation.iova + mip.offset + uint64_t(view.base_layer) * stride;
        if (overlaps_layers(base, mip.slice_bytes, stride, layers, target))
            return true;
        const auto flag_stride = layout.flag_layer_stride();
        const auto flags = allocation.iova + mip.flag_offset + uint64_t(view.base_layer) * flag_stride;
        if (overlaps_layers(flags, mip.flag_slice_bytes, flag_stride, layers, target))
            return true;
    }
    return false;
}

bool overlaps_texture(const SampledTexelBuffer& texture, gfx::GpuRange target)
{
    auto allocation = range(texture.storage);
    allocation.iova += texture.view.offset;
    allocation.bytes -= texture.view.offset;
    return overlap(allocation, target);
}

uint32_t bind_sampled(tex::TextureDescriptor& descriptor, const SampledTexture& texture)
{
    const auto view = range(texture.storage);
    descriptor = tex::pack_texture(texture.layout, texture.view, {view.iova, view.bytes}).sampled;
    return texture.view.mip_count == tex::remaining ?
        texture.layout.spec().mip_levels - texture.view.base_mip : texture.view.mip_count;
}

uint32_t bind_sampled(tex::TextureDescriptor& descriptor, const SampledTexelBuffer& texture)
{
    const auto view = range(texture.storage);
    descriptor = tex::pack_typed_buffer(texture.view, {view.iova, view.bytes});
    return 1;
}

struct PreparedStage {
    gfx::StageUpload upload;
    std::vector<Access> accesses;
    bool feedback = false;
    bool depth_feedback = false;
    // {UBO dword, indirect-argument dword}. Metal's layouts put the
    // first/base vertex and base instance after count and instance count.
    std::vector<std::pair<uint32_t, uint32_t>> indirect_parameters;
};

PreparedStage prepare_stage(const Commands& commands, const RenderPass& pass,
                            const gfx::DirectGraphicsPipeline& pipeline, gfx::Program program,
                            const StageResources& resources, const vfd::Draw& draw,
                            gfx::GpuRange blob, bool patch_indirect = false)
{
    gfx::StageBindings binds{};
    binds.constant_blob = blob;
    binds.base_vertex = draw.base_vertex;
    binds.base_instance = draw.base_instance;
    for (size_t i = 0; i < binds.buffers.size(); ++i)
        binds.buffers[i] = range(resources.buffers[i]);

    std::array<tex::TextureDescriptor, 16> textures;
    std::array<tex::SamplerDescriptor, 16> samplers;
    PreparedStage result;
    const auto attachments = surfaces(pass);
    for (size_t i = 0; i < textures.size(); ++i) {
        if (const auto& slot = resources.textures[i]) {
            std::visit([&](const auto& texture) {
                binds.textures[i] = {.descriptor = &textures[i], .levels = bind_sampled(textures[i], texture),
                                     .format_word = texture.format_word};
            }, *slot);
        }
        if (resources.samplers[i]) {
            samplers[i] = tex::pack_sampler(*resources.samplers[i]);
            binds.samplers[i] = {&samplers[i], resources.sampler_words[i]};
        }
    }

    if (resources.indirect) {
        for (const auto& image : resources.indirect->images) {
            tex::TextureDescriptor descriptor;
            bind_sampled(descriptor, image.texture);
            binds.indirect[0].push_back({image.id, descriptor, image.flags});
        }
        binds.indirect[1] = resources.indirect->samplers;
    }
    result.upload = pipeline.prepare(program, binds);
    if (resources.indirect && result.upload.root_dword != UINT32_MAX) {
        for (const auto& buffer : resources.indirect->buffers)
            merge_access(result.accesses, commands.access(buffer, read | write));
    }
    if (resources.indirect && !result.upload.directories.empty()) {
        for (const auto& image : resources.indirect->images) {
            merge_access(result.accesses, commands.access(image.texture.storage, read));
            for (unsigned j = 0; j < attachments.size(); ++j) {
                if (!attachments[j])
                    continue;
                const auto& target = attachments[j]->backing;
                if (overlaps_texture(image.texture, range(target.storage)) ||
                    (target.flags && overlaps_texture(image.texture, range(target.flags->storage)))) {
                    result.feedback = true;
                    result.depth_feedback |= j >= 8;
                }
            }
        }
    }
    for (size_t i = 0; i < resources.textures.size(); ++i) {
        const auto& texture = resources.textures[i];
        if (!texture || std::ranges::find(result.upload.descriptors, textures[i]) == result.upload.descriptors.end())
            continue;
        std::visit([&](const auto& sampled) {
            merge_access(result.accesses, commands.access(sampled.storage, read));
            for (unsigned j = 0; j < attachments.size(); ++j) {
                if (!attachments[j])
                    continue;
                const auto& target = attachments[j]->backing;
                if (overlaps_texture(sampled, range(target.storage)) ||
                    (target.flags && overlaps_texture(sampled, range(target.flags->storage)))) {
                    result.feedback = true;
                    result.depth_feedback |= j >= 8;
                }
            }
        }, *texture);
    }
    if (draw.indirect && patch_indirect && !result.upload.data.empty()) {
        constexpr uint32_t vertex_marker = 0x4493ab12, instance_marker = 0xc045ce61;
        binds.base_vertex = vertex_marker;
        binds.base_instance = instance_marker;
        const auto probe = pipeline.prepare(program, binds);
        const uint32_t argument = draw.index_type == vfd::IndexType::None ? 2 : 3;
        for (uint32_t i = 0; i < result.upload.data.size(); ++i) {
            if (result.upload.data[i] == probe.data[i])
                continue;
            if (probe.data[i] != vertex_marker && probe.data[i] != instance_marker)
                throw std::logic_error("unrecognized graphics drive parameter");
            result.indirect_parameters.emplace_back(i, argument + (probe.data[i] == instance_marker));
        }
    }
    for (unsigned i = 0; i < resources.buffers.size(); ++i) {
        if ((result.upload.buffer_mask & (1u << i)) && resources.buffers[i].buffer) {
            const bool writable = result.upload.written_buffers & (1u << i);
            merge_access(result.accesses, commands.access(resources.buffers[i], read | (writable ? write : 0u)));
            for (unsigned j = 0; j < attachments.size(); ++j) {
                if (!attachments[j])
                    continue;
                const auto& target = attachments[j]->backing;
                if (overlap(binds.buffers[i], range(target.storage)) ||
                    (target.flags && overlap(binds.buffers[i], range(target.flags->storage)))) {
                    if (writable)
                        throw std::invalid_argument("shader buffer writes alias an active render attachment");
                    result.feedback = true;
                    result.depth_feedback |= j >= 8;
                }
            }
        }
    }
    return result;
}

rop::RopState rop_state(const Draw& draw, const RenderPass& pass, const Pipeline& pipeline,
                        bool depth_feedback)
{
    rop::RopState state{};
    state.framebuffer_width = pass.width;
    state.framebuffer_height = pass.height;
    state.viewport = draw.state.viewport.value_or(rop::Viewport{0, 0, double(pass.width), double(pass.height)});
    state.scissor = draw.state.scissor.value_or(rop::ScissorRect{0, 0, int32_t(pass.width), int32_t(pass.height)});
    // The graphics compiler does not supply a dual-source FS export.
    state.caps.dual_source_blend = false;
    state.rasterizer = draw.state.rasterizer;
    state.rasterizer.sample_count = rop::SampleCount(pass.samples);
    state.depth_stencil = draw.state.depth_stencil;
    state.stencil_reference = draw.state.stencil_reference;
    state.back_stencil_reference = draw.state.back_stencil_reference;
    state.blend = pipeline.blend;
    state.blend.blend_color = draw.state.blend_color;
    const auto fragment = pipeline.shaders->program(gfx::Program::Fragment);
    state.shader = {fragment.discard, fragment.depth_export, fragment.per_sample, depth_feedback};
    const auto depth = pass.depth ? pass.depth->format : rop::PixelFormat::Invalid;
    if (pass.depth && pass.stencil)
        state.depth_stencil_format = rop::PixelFormat::Depth32Float_Stencil8;
    else if (pass.stencil)
        state.depth_stencil_format = rop::PixelFormat::Stencil8;
    else if (pass.depth)
        state.depth_stencil_format = depth;
    const uint32_t shader_depth_format = uint32_t(pass.depth && pass.stencil ?
        rop::PixelFormat::Depth32Float_Stencil8 : depth);
    const bool split_depth = pass.depth && pass.stencil &&
        pipeline.formats.depth_format == uint32_t(depth);
    if (pipeline.formats.samples != pass.samples ||
        (!split_depth && pipeline.formats.depth_format != shader_depth_format))
        throw std::invalid_argument("render pipeline sample count or depth format differs from the pass");
    for (unsigned i = 0; i < pass.colors.size(); ++i) {
        const auto format = pass.colors[i] ? pass.colors[i]->format : rop::PixelFormat::Invalid;
        if (rop::to_metal(format) != pipeline.formats.color_formats[i])
            throw std::invalid_argument("render pipeline color format differs from the pass");
        if (pass.colors[i]) {
            state.color_formats[i] = format;
            state.color_attachment_count = i + 1;
        }
    }
    // The standalone ROP builder models contiguous slots. A disabled hole
    // still has a hardware slot but no blend or color writes.
    for (unsigned i = 0; i < state.color_attachment_count; ++i) {
        if (!pass.colors[i]) {
            state.color_formats[i] = rop::PixelFormat::RGBA8Unorm;
            state.blend.attachments[i] = {.write_mask = 0};
        }
    }
    return state;
}

struct Fetched {
    std::vector<uint32_t> words;
    std::vector<Access> accesses;
};

Fetched vertex_fetch(const Commands& commands, const Draw& draw, const Pipeline& pipeline,
                     gfx::Program program)
{
    Fetched result;
    vfd::VertexState state;
    const auto shader = pipeline.shaders->program(program);
    state.system_values.vertex_id = shader.vertex_id_reg != unused_shader_regid;
    state.system_values.vertex_id_regid = shader.vertex_id_reg;
    state.system_values.instance_id = shader.instance_id_reg != unused_shader_regid;
    state.system_values.instance_id_regid = shader.instance_id_reg;
    std::array<uint32_t, vfd::kMaxAttributes> destinations{};
    destinations.fill(unused_shader_regid);
    for (const auto& attribute : shader.attributes) {
        const auto& layout = pipeline.attributes.at(attribute.index);
        if (layout.format == vfd::VertexFormat::kInvalid)
            throw std::invalid_argument("shader attribute is missing from the vertex descriptor");
        const auto& binding = draw.vertex.buffers.at(layout.buffer_index);
        const auto view = range(binding);
        const auto& step = pipeline.layouts.at(layout.buffer_index);
        state.buffers.at(layout.buffer_index) = {true, view.iova, view.bytes, step.stride, step.step, step.step_rate};
        state.attributes.at(attribute.fetch_slot) = {
            true, layout.format, layout.offset, layout.buffer_index,
            // Validate the source layout with the standalone VFD builder's
            // full-register convention. Install the ir3 component regid
            // below, including nonzero components and packed inputs.
            uint32_t(attribute.fetch_slot) * 8u, attribute.components
        };
        destinations.at(attribute.fetch_slot) = attribute.regid;
        merge_access(result.accesses, commands.access(binding, read));
    }
    // Reserve two distinct registers for the standalone source validation.
    // Hardware sidebands use the shader's actual values after composition.
    state.system_values.vertex_id_regid = 0xf0;
    state.system_values.instance_id_regid = 0xf4;
    state.primitive_restart = draw.primitive_restart;
    state.provoking_vertex_last = draw.provoking_vertex_last;
    if (draw.command.index_type != vfd::IndexType::None) {
        const auto indices = range(draw.index_buffer);
        state.index_buffer = {indices.iova, indices.bytes};
        merge_access(result.accesses, commands.access(draw.index_buffer, read));
    }
    if (draw.command.indirect) {
        const auto args = range(draw.indirect_args);
        const auto metal_bytes = draw.command.index_type == vfd::IndexType::None ? 16u : 20u;
        if (draw.command.args_offset > args.bytes || metal_bytes > args.bytes - draw.command.args_offset)
            throw std::invalid_argument("Metal indirect draw arguments exceed their buffer");
        state.indirect_args = {args.iova, args.bytes};
        merge_access(result.accesses, commands.access(draw.indirect_args, read));
    }
    state.draws.push_back(draw.command);
    result.words = vfd::encode_vfd_stream(state);
    for (size_t at = 0; at < result.words.size();) {
        auto remaining = std::span<const uint32_t>(result.words).subspan(at);
        a830::detail::Packet packet{};
        const auto before = remaining.size();
        if (!a830::detail::read_packet(remaining, packet))
            throw std::logic_error("invalid VFD packet");
        if (packet.register_write && packet.id == vfd::kRegVfdDestCntl) {
            for (size_t i = 0; i < packet.payload.size(); ++i)
                result.words[at + 1 + i] = (destinations[i] << 4) | (packet.payload[i] & 0xf);
        }
        if (packet.register_write && packet.id == vfd::kRegVfdCntl) {
            result.words[at + 2] = shader.vertex_id_reg | uint32_t(shader.instance_id_reg) << 8 |
                                   unused_shader_regid << 16 | unused_shader_regid << 24;
        }
        at += before - remaining.size();
    }
    return result;
}

std::shared_ptr<const Pipeline> texture_variant(Device& device, const Pipeline& base, const Draw& draw);

struct DrawScan {
    std::shared_ptr<const Pipeline> variant;
    std::vector<Access> accesses;
    bool feedback = false;
    bool vertex_writes = false;
    bool shader_writes = false;
};

DrawScan inspect_draw(Device& device, const Commands& commands, const RenderPass& pass, const Draw& draw)
{
    const auto& base = commands.pipeline(draw.pipeline);
    DrawScan result;
    result.variant = texture_variant(device, base, draw);
    const auto& pipeline = result.variant ? *result.variant : base;
    for (const auto stage : {gfx::Program::RenderingVertex, gfx::Program::Fragment}) {
        const bool vertex = stage != gfx::Program::Fragment;
        const auto blob_size = pipeline.shaders->constant_blob(stage).size();
        // prepare() treats the translator blob as opaque. Its real IOVA is
        // substituted when this chunk's upload allocation exists.
        const auto prepared = prepare_stage(commands, pass, *pipeline.shaders, stage,
                                            vertex ? draw.vertex : draw.fragment, draw.command,
                                            {0x1000, blob_size});
        result.feedback |= prepared.feedback;
        // Indirect pointers can alias other buffers. Keep such draws ordered
        // and avoid replaying any vertex stores during binning.
        const bool indirect = prepared.upload.root_dword != UINT32_MAX;
        result.shader_writes |= indirect || prepared.upload.written_buffers != 0;
        result.vertex_writes |= vertex && indirect;
        result.vertex_writes |= vertex && prepared.upload.written_buffers != 0;
        for (const auto& access : prepared.accesses)
            merge_access(result.accesses, access);
    }
    for (const auto& access : vertex_fetch(commands, draw, pipeline, gfx::Program::RenderingVertex).accesses)
        merge_access(result.accesses, access);
    return result;
}

enum class RegisterSource { Pipeline, Raster, Fetch };

// A child IB starts with an empty shadow because every parent tile and every
// BV/BR invocation may leave different state. The window, attachment bases,
// and visibility override live in the parent IB. VFD_CNTL_6 is the sole
// graphics-owned VFD register (fragment primitive ID).
class DrawStream {
public:
    DrawStream(bool sysmem, bool binning) : sysmem_(sysmem), binning_(binning) {}

    void emit(std::span<const uint32_t> stream, RegisterSource source)
    {
        while (!stream.empty()) {
            const auto before = stream;
            a830::detail::Packet packet{};
            if (!a830::detail::read_packet(stream, packet))
                throw std::logic_error("invalid graphics component PM4");
            if (!packet.register_write) {
                if (source != RegisterSource::Fetch || packet.id != CP_WAIT_FOR_IDLE)
                    words.insert(words.end(), before.begin(), stream.begin());
                continue;
            }
            size_t first = 0;
            while (first < packet.payload.size()) {
                const auto keep = [&](size_t i) { return owns(source, packet.id + uint32_t(i)); };
                if (!keep(first)) {
                    ++first;
                    continue;
                }
                size_t end = first + 1;
                while (end < packet.payload.size() && keep(end))
                    ++end;
                const auto block = packet.payload.subspan(first, end - first);
                bool changed = false;
                for (auto i = first; i < end; ++i) {
                    const auto reg = packet.id + uint32_t(i);
                    const auto previous = shadow_.find(reg);
                    changed |= previous == shadow_.end() || previous->second != packet.payload[i];
                }
                if (changed) {
                    // Keep contiguous groups intact. In particular, updating
                    // an address's low word still writes its high word.
                    append_registers(words, packet.id + uint32_t(first), block);
                    for (auto i = first; i < end; ++i)
                        shadow_[packet.id + uint32_t(i)] = packet.payload[i];
                }
                first = end;
            }
        }
    }

    void sync(bool feedback)
    {
        if (feedback && !binning_) {
            append_packet(words, CP_EVENT_WRITE7, {CCU_CLEAN_COLOR});
            append_packet(words, CP_EVENT_WRITE7, {CCU_CLEAN_DEPTH});
            append_packet(words, CP_EVENT_WRITE7, {CACHE_CLEAN});
            append_packet(words, CP_EVENT_WRITE7, {CACHE_INVALIDATE7});
        }
        append_packet(words, CP_WAIT_FOR_IDLE, {});
    }

    std::vector<uint32_t> words;

private:
    bool owns(RegisterSource source, uint32_t address) const
    {
        const bool msaa = address == REG_A6XX_TPL1_RAS_MSAA_CNTL ||
            address == REG_A6XX_TPL1_DEST_MSAA_CNTL ||
            address == GRAS_SC_RAS_MSAA_CNTL(A8XX).reg || address == GRAS_SC_DEST_MSAA_CNTL(A8XX).reg ||
            address == REG_A6XX_RB_RAS_MSAA_CNTL || address == REG_A6XX_RB_DEST_MSAA_CNTL;
        if (msaa)
            return !sysmem_ && source == RegisterSource::Pipeline;
        if (address == GRAS_SU_DEPTH_PLANE_CNTL(A8XX).reg || address == REG_A6XX_RB_DEPTH_PLANE_CNTL)
            return source == RegisterSource::Raster;
        if (address == vfd::kRegVfdCntl + 6)
            return source == RegisterSource::Pipeline;
        if (address == vfd::kRegPcCntl || address == vfd::kRegVpcPcCntl ||
            address == vfd::kRegPcVsInputCntl || address == vfd::kRegVfdModeCntl ||
            (address >= vfd::kRegVfdCntl && address < vfd::kRegVfdCntl + 6) ||
            (address >= vfd::kRegVfdDestCntl && address < vfd::kRegVfdDestCntl + vfd::kFetchSlots))
            return source == RegisterSource::Fetch;
        return true;
    }

    bool sysmem_, binning_;
    std::map<uint32_t, uint32_t> shadow_;
};

class Uploads {
public:
    Uploads(Device& device, Chunk& chunk) : device_(device), chunk_(chunk) {}

    gfx::GpuRange copy(std::span<const std::byte> bytes, uint32_t alignment, uint32_t flags = read)
    {
        if (bytes.empty())
            return {};
        auto view = allocate(bytes.size(), alignment, flags);
        std::memcpy(current_->cpu + (view.iova - current_->address), bytes.data(), bytes.size());
        return view;
    }

    uint64_t roots(const StageResources& resources, uint32_t bindings)
    {
        namespace compute = piano::a830::detail;
        using Table = compute::RootTable;
        piano_direct_shader shader{};
        shader.bindings = bindings;
        compute::Dispatch dispatch{.shader = shader};
        std::vector<compute::GpuRange> ranges;
        if (resources.indirect) {
            for (const auto& view : resources.indirect->buffers) {
                const auto buffer = range(view);
                ranges.push_back({buffer.iova, buffer.bytes});
            }
        }
        const size_t extra = ranges.empty() ? 0 : (ranges.size() + buffer_slots) * sizeof(Table::Entry);
        auto view = allocate(sizeof(Table) + extra, 32, read | write);
        auto* memory = current_->cpu + (view.iova - current_->address);
        dispatch.root_table = {view.iova, view.bytes};
        for (size_t slot = 0; slot < resources.buffers.size(); ++slot) {
            const auto buffer = range(resources.buffers[slot]);
            dispatch.arguments[slot] = {buffer.iova, buffer.bytes};
        }
        auto table = compute::pack_roots(dispatch);
        if (extra)
            compute::append_resident_ranges(table, ranges, memory + sizeof(Table));
        std::memcpy(memory, &table, sizeof(table));
        return view.iova;
    }

    gfx::GpuRange allocate(uint64_t bytes, uint32_t alignment, uint32_t flags)
    {
        if (!bytes)
            return {};
        auto at = (used_ + alignment - 1) & ~(uint64_t(alignment) - 1);
        if (!current_ || bytes > current_->length - std::min(at, current_->length)) {
            current_ = device_.allocate(std::max<uint64_t>(bytes, 256u << 10));
            at = 0;
        }
        used_ = at + bytes;
        merge_access(chunk_.accesses, {current_, flags});
        return {current_->address + at, bytes};
    }

private:
    Device& device_;
    Chunk& chunk_;
    std::shared_ptr<Allocation> current_;
    uint64_t used_ = 0;
};

struct PipelineUpload {
    std::array<gfx::ResidentStage, 3> immutable;
    std::array<gfx::GpuRange, 2> blobs;
};

class DrawUploads {
public:
    DrawUploads(Device& device, Chunk& chunk) : uploads_(device, chunk) {}

    gfx::ResidentStage bind(const Pipeline& pipeline, gfx::Program stage,
                            const Commands& commands, const RenderPass& pass, const Draw& draw,
                            bool& feedback, bool& depth_feedback, std::vector<uint32_t>& parameters)
    {
        const auto index = unsigned(stage);
        const bool fragment = stage == gfx::Program::Fragment;
        auto& entry = programs_[pipeline.shaders.get()];
        auto& resident = entry.immutable[index];
        if (!resident.binary.bytes) {
            const auto info = pipeline.shaders->program(stage);
            resident.binary = uploads_.copy(std::as_bytes(info.binary), 128);
            // A stage has its own scratch. Adjacent draws of the same shader
            // reuse it after the child IB's WFI.
            resident.private_memory = uploads_.allocate(info.private_bytes, 4096, read | write);
        }
        auto& blob = entry.blobs[fragment];
        if (!blob.bytes)
            blob = uploads_.copy(std::as_bytes(pipeline.shaders->constant_blob(stage)), 16);
        auto prepared = prepare_stage(commands, pass, *pipeline.shaders, stage,
                                            fragment ? draw.fragment : draw.vertex, draw.command, blob, true);
        feedback |= prepared.feedback;
        depth_feedback |= prepared.depth_feedback;
        auto bound = resident;
        if (prepared.upload.root_dword != UINT32_MAX) {
            const uint64_t root = uploads_.roots(fragment ? draw.fragment : draw.vertex, prepared.upload.buffer_mask);
            std::memcpy(prepared.upload.data.data() + prepared.upload.root_dword, &root, sizeof(root));
        }
        if (prepared.upload.status_dword != UINT32_MAX) {
            const uint64_t status = uploads_.copy(std::array<std::byte, 32>{}, 32, read | write).iova;
            std::memcpy(prepared.upload.data.data() + prepared.upload.status_dword, &status, sizeof(status));
        }
        for (const auto& directory : prepared.upload.directories) {
            const auto buffer = uploads_.copy(std::as_bytes(std::span(directory.rows)), 16);
            auto* record = prepared.upload.data.data() + directory.dword;
            record[0] = uint32_t(buffer.iova);
            record[1] = uint32_t(buffer.iova >> 32);
            record[2] = uint32_t(buffer.bytes);
        }
        if (!prepared.upload.null_images.empty()) {
            const auto layout = tex::TextureLayout::create({});
            const auto zeros = uploads_.copy(std::vector<std::byte>(layout.size_bytes()), 4096);
            const auto neutral = tex::pack_texture(layout, {}, {zeros.iova, zeros.bytes}).sampled;
            for (const auto slot : prepared.upload.null_images)
                prepared.upload.descriptors.at(slot) = neutral;
        }
        const bool copy_parameters = !prepared.indirect_parameters.empty();
        bound.data = uploads_.copy(std::as_bytes(std::span(prepared.upload.data)), 16,
                                   read | (copy_parameters ? write : 0));
        if (copy_parameters) {
            const auto args = range(draw.indirect_args).iova + draw.command.args_offset;
            for (const auto& [dst, src] : prepared.indirect_parameters) {
                const uint64_t dest = bound.data.iova + 4 * dst;
                const uint64_t source = args + 4 * src;
                append_packet(parameters, CP_MEM_TO_MEM,
                              {0, uint32_t(dest), uint32_t(dest >> 32),
                               uint32_t(source), uint32_t(source >> 32)});
            }
        }
        bound.descriptors = uploads_.copy(std::as_bytes(std::span(prepared.upload.descriptors)), 64);
        return bound;
    }

private:
    Uploads uploads_;
    std::map<const gfx::DirectGraphicsPipeline*, PipelineUpload> programs_;
};

std::vector<uint32_t> lower_draws(Device& device, Commands& commands, Chunk& chunk,
                                  const RenderPass& pass, std::span<const Draw> draws,
                                  std::span<const DrawScan> scans, bool sysmem, bool binning, bool writes)
{
    if (draws.empty())
        return {};
    const auto stage = binning ? gfx::Program::BinningVertex : gfx::Program::RenderingVertex;
    DrawStream stream(sysmem, binning);
    DrawUploads uploads(device, chunk);
    for (size_t i = 0; i < draws.size(); ++i) {
        const auto& draw = draws[i];
        const auto& pipeline = scans[i].variant ? *scans[i].variant : commands.pipeline(draw.pipeline);
        bool feedback = false, depth_feedback = false;
        std::vector<uint32_t> parameters;
        auto vertex = uploads.bind(pipeline, stage, commands, pass, draw, feedback, depth_feedback, parameters);
        gfx::ResidentStage fragment{};
        if (!binning)
            fragment = uploads.bind(pipeline, gfx::Program::Fragment, commands, pass, draw,
                                    feedback, depth_feedback, parameters);
        auto state = rop_state(draw, pass, pipeline, depth_feedback);
        if (binning) {
            // BV builds visibility before attachments are set up. Bypass
            // depth/stencil with FS so BV doesn't consult stale tile state.
            state.depth_stencil = {.depth_write_enabled = false};
            state.shader = {false, false, false, false};
            state.rasterizer.depth_plane = rop::DepthPlaneMode::Auto;
        }
        const auto shader = pipeline.shaders->emit(binning ? gfx::Pass::Binning : gfx::Pass::Rendering,
                                                   vertex, fragment,
                                                   {draw.primitive_restart, draw.provoking_vertex_last,
                                                    state.blend.alpha_to_coverage, depth_feedback});
        // gfx exposes discard and depth export in ProgramInfo. Its output
        // control also tells ROP about sample-mask and stencil exports.
        if (!binning) {
            auto program_packets = std::span<const uint32_t>(shader);
            a830::detail::Packet packet{};
            bool forced_late = false, exports_stencil = false;
            while (a830::detail::read_packet(program_packets, packet)) {
                if (!packet.register_write)
                    continue;
                if (packet.id == REG_A6XX_RB_PS_OUTPUT_CNTL) {
                    const auto output = packet.payload.front();
                    exports_stencil = output & A6XX_RB_PS_OUTPUT_CNTL_FRAG_WRITES_STENCILREF;
                    state.shader.kills_fragments |= exports_stencil ||
                        (output & A6XX_RB_PS_OUTPUT_CNTL_FRAG_WRITES_SAMPMASK);
                }
                if (packet.id == REG_A6XX_RB_DEPTH_PLANE_CNTL)
                    forced_late = packet.payload.front() == A6XX_LATE_Z;
            }
            if (forced_late && (state.shader.writes_depth || depth_feedback || exports_stencil) &&
                state.rasterizer.depth_plane == rop::DepthPlaneMode::Auto)
                state.rasterizer.depth_plane = rop::DepthPlaneMode::ForceLateZ;
        }
        const uint32_t raster_groups = binning ?
            rop::kRopRasterizer | rop::kRopViewport | rop::kRopScissor | rop::kRopDepthStencil :
            rop::kRopAllGroups;
        const auto fixed = rop::emit_rop_state(state, raster_groups);
        const auto fetch = vertex_fetch(commands, draw, pipeline, stage);
        stream.sync(feedback || (writes && i > 0));
        if (!parameters.empty()) {
            append_packet(stream.words, CP_WAIT_FOR_ME, {});
            stream.words.insert(stream.words.end(), parameters.begin(), parameters.end());
            append_packet(stream.words, CP_WAIT_MEM_WRITES, {});
            append_packet(stream.words, CP_EVENT_WRITE7, {CACHE_INVALIDATE7});
            append_packet(stream.words, CP_WAIT_FOR_IDLE, {});
        }
        stream.emit(shader, RegisterSource::Pipeline);
        stream.emit(fixed, RegisterSource::Raster);
        stream.emit(fetch.words, RegisterSource::Fetch);
        if (stream.words.size() > ib_limit)
            throw ChunkTooLarge{};
    }
    verify_pm4(stream.words);
    return std::move(stream.words);
}

std::shared_ptr<Allocation> upload_words(Device& device, Chunk& chunk, std::span<const uint32_t> words)
{
    if (words.empty())
        return {};
    auto allocation = device.allocate(words.size_bytes(), {}, {}, false, 0, true);
    std::memcpy(allocation->cpu, words.data(), words.size_bytes());
    merge_access(chunk.accesses, {allocation, read});
    return allocation;
}

tiler::GpuRange allocation_range(const std::shared_ptr<Allocation>& bo)
{
    return bo ? tiler::GpuRange{bo->address, bo->length} : tiler::GpuRange{};
}

bool needs_gmem(const RenderPass& pass)
{
    if (pass.samples > 1)
        return true;
    for (const auto* attachment : surfaces(pass))
        if (attachment && !attachment->backing.storage.buffer)
            return true;
    return false;
}

Mode select_mode(const RenderPass& pass, tiler::Pass& native, std::span<const DrawScan> scans)
{
    auto requested = pass.mode;
    if (const auto override_mode = environment_mode(); override_mode != Mode::Automatic)
        requested = override_mode;
    native.draw_count = uint32_t(scans.size());
    const bool mandatory_gmem = needs_gmem(pass);
    const bool compressed = std::ranges::any_of(surfaces(pass), [](const auto* att) {
        return att && att->backing.flags.has_value();
    });
    if (compressed && (mandatory_gmem || requested == Mode::Gmem))
        throw std::invalid_argument("GMEM attachment transfers require uncompressed target views");
    const bool feedback = std::ranges::any_of(scans, &DrawScan::feedback);
    const bool vertex_writes = std::ranges::any_of(scans, &DrawScan::vertex_writes);
    const bool shader_writes = std::ranges::any_of(scans, &DrawScan::shader_writes);
    native.texture_feedback = feedback;
    native.non_framebuffer_barrier = shader_writes && scans.size() > 1;
    if (vertex_writes || scans.empty())
        native.binning = tiler::Binning::Disabled;

    if (requested == Mode::Sysmem && mandatory_gmem)
        throw std::invalid_argument("SYSMEM override cannot serve a multisample or memoryless pass");
    const bool depth_workload = pass.depth &&
        (native.draw_count > 1 || (uint64_t(pass.width) * pass.height >= 512 * 512 && native.draw_count));
    const bool try_gmem = requested == Mode::Gmem || mandatory_gmem ||
        (requested == Mode::Automatic && !compressed && !pass.latency_sensitive &&
         (pass.prefer_gmem || depth_workload));
    native.force_sysmem = !try_gmem;
    const auto plan = tiler::plan(native);
    if (!plan)
        throw std::invalid_argument("invalid direct render pass");
    if (plan->use_sysmem && plan->fallback != tiler::Fallback::Empty &&
        (mandatory_gmem || requested == Mode::Gmem))
        throw std::invalid_argument("GMEM cannot represent this pass (tiler reason " +
                                    std::to_string(unsigned(plan->fallback)) + ")");
    if (!plan->use_sysmem && vertex_writes && plan->tiles_x * plan->tiles_y > 1) {
        if (mandatory_gmem || requested == Mode::Gmem)
            throw std::invalid_argument("GMEM would replay vertex shader writes on multiple tiles");
        native.force_sysmem = true;
        return Mode::Sysmem;
    }
    return plan->use_sysmem ? Mode::Sysmem : Mode::Gmem;
}

void emit_pass_state(std::vector<uint32_t>& words, const RenderPass& pass, Mode mode)
{
    // These registers survive the window/scissor and attachment programming
    // in both pass builders. A subsequent pass always starts a new image.
    append_packet(words, CP_SET_DRAW_STATE, {CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS, 0, 0});
    uint32_t srgb_mask = 0;
    for (unsigned i = 0; i < pass.colors.size(); ++i)
        if (pass.colors[i] && srgb(pass.colors[i]->format))
            srgb_mask |= 1u << i;
    append_registers(words, REG_A6XX_RB_SRGB_CNTL, std::array{srgb_mask});
    append_registers(words, REG_A6XX_SP_SRGB_CNTL, std::array{srgb_mask});
    if (mode == Mode::Gmem) {
        append_registers(words, GRAS_LRZ_CNTL(A8XX).reg, std::array{0u});
        append_registers(words, REG_A6XX_RB_LRZ_CNTL, std::array{0u});
        append_registers(words, GRAS_CL_ARRAY_SIZE(A8XX).reg, std::array{pass.layers - 1});
    }
    append_registers(words, REG_A6XX_RB_DITHER_CNTL, std::array{0u});
    append_registers(words, SP_DITHER_CNTL(A8XX).reg, std::array{0u});
}

bool build_chunk(Device& device, Commands& commands, const RenderPass& pass, tiler::Pass native,
                 Mode mode, std::span<const Draw> draws, std::span<const DrawScan> scans)
{
    Chunk chunk;
    chunk.accesses = attachment_accesses(commands, pass, mode == Mode::Gmem, !draws.empty());
    for (auto access : commands.transfer_accesses)
        merge_access(chunk.accesses, access);
    bool writes = false;
    for (const auto& scan : scans) {
        writes |= scan.shader_writes;
        for (const auto& access : scan.accesses)
            merge_access(chunk.accesses, access);
    }
    if (chunk.accesses.size() >= device.manifest_capacity())
        return false;

    CommandInfo info;
    info.mode = mode;
    const auto layout = tiler::plan(native);
    if (!layout)
        throw std::logic_error("render chunk has an invalid tiler plan");
    info.tiles = *layout;
    const bool binning = mode == Mode::Gmem && layout->hw_binning && !draws.empty();

    info.rendering = lower_draws(device, commands, chunk, pass, draws, scans, mode == Mode::Sysmem, false, writes);
    const auto render_ib = upload_words(device, chunk, info.rendering);
    std::vector<uint32_t> pass_words;
    if (mode == Mode::Sysmem) {
        const auto gmem_bytes = device.memory->gpu.gmem_bytes;
        sysmem::Resources resources{
            .draw_ib = allocation_range(render_ib),
            .gmem_capacity = gmem_bytes ? gmem_bytes : sysmem::native_gmem_capacity,
        };
        const auto flags = [](const std::optional<Attachment>& attachment) -> std::optional<sysmem::FlagSurface> {
            if (!attachment || !attachment->backing.flags)
                return std::nullopt;
            const auto& flags = *attachment->backing.flags;
            return sysmem::FlagSurface{tile_range(range(flags.storage)), flags.row_pitch, flags.layer_stride};
        };
        for (unsigned i = 0; i < pass.colors.size(); ++i)
            resources.color_flags[i] = flags(pass.colors[i]);
        resources.depth_flags = flags(pass.depth);
        auto stream = sysmem::build(native, resources);
        if (stream.error == sysmem::BuildError::CommandTooLarge)
            throw ChunkTooLarge{};
        if (stream.error != sysmem::BuildError::None)
            throw std::invalid_argument("SYSMEM pass build failed (" +
                                        std::to_string(unsigned(stream.error)) + ")");
        pass_words = std::move(stream.words);
    } else {
        tiler::Resources resources;
        resources.draw_ib = allocation_range(render_ib);
        if (binning) {
            info.binning = lower_draws(device, commands, chunk, pass, draws, scans, false, true, writes);
            resources.binning_ib = allocation_range(upload_words(device, chunk, info.binning));
            const auto visibility = device.allocate(tiler::vsc_layout()->bytes);
            chunk.overflow = device.allocate(tiler::vsc_overflow_bytes);
            resources.vsc = allocation_range(visibility);
            resources.vsc_overflow = allocation_range(chunk.overflow);
            merge_access(chunk.accesses, {visibility, read | write});
            merge_access(chunk.accesses, {chunk.overflow, read | write});
        }
        auto stream = tiler::build(native, resources);
        if (stream.error == tiler::BuildError::CommandTooLarge)
            throw ChunkTooLarge{};
        if (stream.error != tiler::BuildError::None)
            throw std::invalid_argument("GMEM pass build failed (" +
                                        std::to_string(unsigned(stream.error)) + ")");
        info.tiles = stream.layout;
        pass_words = std::move(stream.words);
    }
    if (pass_words.empty())
        return true;

    // Both parent builders start by selecting BR. Keep that packet before
    // programming the attachment-wide state, including the sRGB mirrors.
    auto tail = std::span<const uint32_t>(pass_words);
    a830::detail::Packet first{};
    if (!a830::detail::read_packet(tail, first) || first.register_write || first.id != CP_THREAD_CONTROL)
        throw std::logic_error("render pass builder did not select the command processor thread");
    const auto prefix = std::span<const uint32_t>(pass_words).first(pass_words.size() - tail.size());
    info.primary.insert(info.primary.end(), prefix.begin(), prefix.end());
    emit_pass_state(info.primary, pass, mode);
    info.primary.insert(info.primary.end(), tail.begin(), tail.end());
    if (mode == Mode::Gmem)
        append_packet(info.primary, CP_EVENT_WRITE7, {CACHE_CLEAN});
    append_packet(info.primary, CP_EVENT_WRITE7, {CACHE_INVALIDATE7});
    append_packet(info.primary, CP_WAIT_FOR_IDLE, {});
    if (info.primary.size() > ib_limit)
        throw ChunkTooLarge{};
    verify_pm4(info.primary);
    if (chunk.accesses.size() + 1 > device.manifest_capacity())
        return false;
    const auto primary = upload_words(device, chunk, info.primary);
    finish_chunk(chunk, *device.memory, {primary, read}, uint32_t(info.primary.size()));
    info.manifest_entries = chunk.wire.access_count;
    info.submit_buffers = chunk.wire.base.buffer_count;
    commands.chunks.push_back(std::move(chunk));
    commands.info.push_back(std::move(info));
    return true;
}

bool try_chunk(Device& device, Commands& commands, const RenderPass& pass, tiler::Pass native,
               Mode mode, std::span<const Draw> draws, std::span<const DrawScan> scans)
{
    try {
        return build_chunk(device, commands, pass, native, mode, draws, scans);
    } catch (const ChunkTooLarge&) {
        return false;
    }
}

void for_each_attachment(RenderPass& pass, auto&& fn)
{
    for (unsigned i = 0; i < pass.colors.size(); ++i)
        if (pass.colors[i])
            fn(*pass.colors[i], i);
    if (pass.depth)
        fn(*pass.depth, 8);
    if (pass.stencil)
        fn(*pass.stencil, 9);
}

pipe_format spill_format(tiler::Format format)
{
    using F = tiler::Format;
    switch (format) {
    case F::RGBA8: return PIPE_FORMAT_R8G8B8A8_UNORM;
    case F::BGRA8: return PIPE_FORMAT_B8G8R8A8_UNORM;
    case F::BGR10A2: return PIPE_FORMAT_B10G10R10A2_UNORM;
    case F::RGBA16Float: return PIPE_FORMAT_R16G16B16A16_FLOAT;
    case F::RGBA32Float: return PIPE_FORMAT_R32G32B32A32_FLOAT;
    case F::Depth16: return PIPE_FORMAT_Z16_UNORM;
    case F::Depth24Stencil8: return PIPE_FORMAT_Z24_UNORM_S8_UINT;
    case F::Depth32Float: return PIPE_FORMAT_Z32_FLOAT;
    case F::Stencil8: return PIPE_FORMAT_S8_UINT;
    }
    switch (tiler::metal_color(format)) {
#define DIRECT_FORMAT(...)
#define DIRECT_COLOR(name, metal, id, pipe, ...) case id: return PIPE_FORMAT_##pipe;
#include "../tex/DirectFormats.inc"
#undef DIRECT_FORMAT
    default: throw std::invalid_argument("unsupported GMEM spill format");
    }
}

std::array<std::optional<Surface>, 10> spill_surfaces(
    DirectRenderEngine& engine, const Device& device, const RenderPass& pass)
{
    const fd_dev_id id{.chip_id = device.memory->gpu.chip_id};
    const auto gpu = fd_dev_info(&id);
    std::array<std::optional<Surface>, 10> result;
    const auto attachments = surfaces(pass);
    for (unsigned i = 0; i < attachments.size(); ++i) {
        const auto* att = attachments[i];
        if (!att || att->backing.storage.buffer)
            continue;
        const auto native = native_attachment(*att, i);
        const fdl_image_params params{
            .format = spill_format(native.format), .nr_samples = pass.samples,
            .width0 = pass.width, .height0 = pass.height, .depth0 = 1, .mip_levels = 1,
            .array_size = pass.layers, .tile_mode = TILE6_3, .force_disable_linear_fallback = true,
        };
        fdl_layout layout{};
        if (!fdl6_layout_image(&layout, &gpu, &params, nullptr))
            throw std::length_error("cannot back a split memoryless GMEM attachment");
        result[i] = Surface{.storage = {engine.allocate(layout.size), fdl_surface_offset(&layout, 0, 0)},
                            .row_pitch = fdl_pitch(&layout, 0),
                            .layer_stride = fdl_layer_stride(&layout, 0),
                            .tiled = fdl_tile_mode(&layout, 0) != TILE6_LINEAR};
    }
    return result;
}

// The event window rounds outward to 16x4. Keep its padding out of adjacent
// mips and planes, even in mandatory GMEM passes. Copy at execution, not encode.
void stage_edges(DirectRenderEngine& engine, Commands& commands, RenderPass& pass, Mode mode)
{
    using namespace tiler::pass_detail;
    const auto region = pass.render_area.value_or(tiler::Rect{0, 0, pass.width, pass.height});
    auto stage = [&](Surface& surface, uint32_t cpp, bool load, bool store, bool event) {
        if (!surface.storage.buffer || surface.tiled || (!load && !store)) return;
        const auto size = range(surface.storage).bytes;
        const auto stride = surface.layer_stride;
        const auto pitch = surface.row_pitch;
        const uint64_t row = pass.width * cpp;
        const uint64_t logical = uint64_t(pass.height - 1) * pitch + row;
        const auto fits = [&](uint64_t bytes) {
            return bytes <= size && (!surface.layer_bytes || bytes <= surface.layer_bytes) &&
                   (pass.layers == 1 || (stride >= bytes && stride <= (size - bytes) / (pass.layers - 1)));
        };
        if (pitch < row || !fits(logical))
            throw std::invalid_argument("render surface lacks the final logical texel");
        const auto alignment = event ? std::max(64u, 16 * cpp) : 64u;
        const auto height = event ? (pass.height + 3) & ~3u : pass.height;
        if (!(pitch % alignment) && fits(uint64_t(pitch) * height)) return;
        const auto padded = uint32_t((row + alignment - 1) & ~(uint64_t(alignment) - 1));
        const auto step = uint64_t(padded) * height;
        auto temporary = engine.allocate(step * pass.layers);
        const auto original = surface.storage;
        merge_access(commands.transfer_accesses, commands.access(original, (load ? read : 0) | (store ? write : 0)));
        const auto layers = pass.layers;
        const auto copy = [=](bool upload) {
            for (uint32_t layer = 0; layer < layers; ++layer) {
                auto* a = original.buffer.contents().data() + original.offset + stride * layer;
                auto* b = temporary.contents().data() + step * layer;
                for (uint32_t y = region.y; y < region.y + region.height; ++y) {
                    auto* src = a + uint64_t(y) * pitch + region.x * cpp;
                    auto* dst = b + uint64_t(y) * padded + region.x * cpp;
                    if (upload) std::memcpy(dst, src, region.width * cpp);
                    else std::memcpy(src, dst, region.width * cpp);
                }
            }
        };
        if (load) commands.before.emplace_back([copy] { copy(true); });
        if (store) commands.after.emplace_back([copy] { copy(false); });
        surface = Surface{{temporary}, padded, step};
    };
    for_each_attachment(pass, [&](Attachment& att, unsigned) {
        const auto cpp = format_info(native_format(att.format)).cpp;
        stage(att.backing, cpp * pass.samples, att.load == tiler::LoadAction::Load, stores(att.store),
              mode == Mode::Gmem || att.load == tiler::LoadAction::Clear);
        if (resolves(att.store)) stage(att.resolve, cpp, false, true, true);
    });
}

void split_pass(DirectRenderEngine& engine, Device& device, Commands& commands,
                const RenderPass& original, const tiler::Pass& plan, Mode mode,
                std::span<const Draw> draws, std::span<const DrawScan> scans)
{
    const auto spill = mode == Mode::Gmem ? spill_surfaces(engine, device, original) :
                                          std::array<std::optional<Surface>, 10>{};
    // Finish composing all chunks before submitting any. Intermediate GMEM
    // chunks materialize their samples with STORE and reload them at the
    // next chunk. Resolve and the caller's final store occur only at the end.
    for (size_t at = 0; at < draws.size();) {
        size_t count = std::min(draws.size() - at, size_t(128));
        for (;;) {
            auto pass = original;
            for_each_attachment(pass, [&](Attachment& attachment, unsigned id) {
                if (spill[id])
                    attachment.backing = *spill[id];
                if (at)
                    attachment.load = tiler::LoadAction::Load;
                if (at + count < draws.size())
                    attachment.store = tiler::StoreAction::Store;
            });
            auto native = native_pass(pass);
            native.force_sysmem = plan.force_sysmem;
            native.binning = plan.binning;
            native.texture_feedback = plan.texture_feedback;
            native.non_framebuffer_barrier = plan.non_framebuffer_barrier;
            if (try_chunk(device, commands, pass, native, mode,
                          draws.subspan(at, count), scans.subspan(at, count)))
                break;
            if (count == 1)
                throw std::length_error("one draw exceeds the PianoA830 render IB or manifest capacity");
            count /= 2;
        }
        at += count;
    }
}

class Specialization {
public:
    explicit Specialization(const PipelineDescriptor& desc)
    {
        const AirInput vs(std::as_bytes(desc.vertex.bytes), desc.vertex.entry, desc.vertex_constants, desc.vertex_links);
        const AirInput fs(std::as_bytes(desc.fragment.bytes), desc.fragment.entry, desc.fragment_constants, desc.fragment_links);
        if (!piano_render_gfx_specialize(vs.values.data(), vs.values.size(), fs.values.data(), fs.values.size(),
                                         vs.links.data(), vs.links.size(), fs.links.data(), fs.links.size()))
            throw std::invalid_argument("invalid Metal graphics function constants or linked libraries");
    }
    ~Specialization() { piano_render_gfx_clear_specialization(); }
};

class CacheKey {
public:
    void word(uint32_t value)
    {
        bytes(std::as_bytes(std::span(&value, 1)));
    }

    void bytes(std::span<const std::byte> value)
    {
        const uint64_t size = value.size();
        const auto tag = std::as_bytes(std::span(&size, 1));
        bytes_.insert(bytes_.end(), tag.begin(), tag.end());
        bytes_.insert(bytes_.end(), value.begin(), value.end());
    }

    void name(std::string_view value) { bytes(std::as_bytes(std::span(value))); }

    void values(std::span<const FunctionConstant> constants)
    {
        word(uint32_t(constants.size()));
        for (const auto& constant : constants) {
            word(constant.index);
            word(constant.metal_data_type);
            name(constant.name);
            bytes(constant.bytes);
        }
    }

    void stage(gfx::ShaderSource shader, std::span<const FunctionConstant> constants,
               std::span<const LinkedAirFunction> links)
    {
        name(shader.entry);
        bytes(std::as_bytes(shader.bytes));
        values(constants);
        word(uint32_t(links.size()));
        for (const auto& link : links) {
            word(uint32_t(link.visibility));
            name(link.entry);
            name(link.specialized_name);
            bytes(link.air);
            values(link.constants);
        }
    }

    DirectShaderKey get(const NativeAdrenoAbiDeviceInfo& gpu) const
    {
        return *make_direct_shader_key({.chip_id = gpu.chip_id, .uche_trap = gpu.uche_trap_base,
            .build_tag = "render:" PIANO_DIRECT_BUILD_TAG, .source = bytes_});
    }

private:
    std::vector<std::byte> bytes_;
};

template<class Compile>
std::shared_ptr<const gfx::DirectGraphicsPipeline>
cached_pipeline(Device& device, DirectShaderKey digest, bool native_only, Compile compile)
{
    std::lock_guard lock(device.cache_mutex);
    auto found = device.pipelines.find(digest.bytes);
    const auto timestamp = device.stats.hits + device.stats.compilations + 1;
    if (found == device.pipelines.end()) {
        RenderCacheScope cache(device.shader_cache, digest, native_only);
        auto shaders = std::make_shared<gfx::DirectGraphicsPipeline>(compile());
        cache.publish();
        device.stats.translations += cache.translated;
        if (device.pipelines.size() == 128) {
            const auto oldest = std::ranges::min_element(device.pipelines, {},
                [](const auto& entry) { return entry.second.used; });
            device.pipelines.erase(oldest);
        }
        found = device.pipelines.emplace(digest.bytes, Device::CacheEntry{std::move(shaders), timestamp}).first;
        if (cache.compiled)
            ++device.stats.compilations;
        else
            ++device.stats.hits;
    } else {
        ++device.stats.hits;
        found->second.used = timestamp;
    }
    return found->second.pipeline;
}

uint64_t texture_classes(const StageResources& stage, uint64_t mask)
{
    uint64_t result = 0;
    for (size_t i = 0; mask; ++i, mask >>= 2) {
        if (!(mask & 3) || !stage.textures[i])
            continue;
        const auto& resource = *stage.textures[i];
        const auto* image = std::get_if<SampledTexture>(&resource);
        const auto format = image ? image->layout.spec().format : std::get<SampledTexelBuffer>(resource).view.format;
        using F = tex::Format;
        const auto xr = format == F::bgr10_xr || format == F::bgr10_xr_srgb ? GFX_XR_BGR :
                        format == F::bgra10_xr || format == F::bgra10_xr_srgb ? GFX_XR_BGRA : GFX_XR_NONE;
        if (format == F::bgr10_xr_srgb || format == F::bgra10_xr_srgb)
            result |= UINT64_C(1) << (32 + i);
        result |= uint32_t(xr) << (2 * i);
    }
    return result;
}

std::shared_ptr<const Pipeline> texture_variant(Device& device, const Pipeline& base, const Draw& draw)
{
    using Classes = gfx::DirectGraphicsPipeline::TextureClasses;
    const auto mask = base.shaders->texture_mask();
    const Classes classes{texture_classes(draw.vertex, mask[0]), texture_classes(draw.fragment, mask[1])};
    if (classes == Classes{})
        return {};

    CacheKey key;
    key.name("sampled-xr10");
    key.bytes(std::as_bytes(std::span(base.key.bytes)));
    for (const auto bits : classes) {
        key.word(uint32_t(bits));
        key.word(uint32_t(bits >> 32));
    }
    auto variant = std::make_shared<Pipeline>(base);
    variant->shaders = cached_pipeline(device, key.get(device.memory->gpu), true, [&] {
        return base.shaders->specialize_textures(classes);
    });
    return variant;
}

} // namespace

// Row 2 of direct_defaults.h: on by default except in WindowServer; the
// resolver order lives in NativeAdrenoDirectShared.h.
bool enabled() noexcept
{
    return native_adreno_direct_render_requested();
}

Mode environment_mode() noexcept
{
    const auto* setting = std::getenv("PIANO_DIRECT_RENDER_MODE");
    const auto mode = setting ? std::string_view(setting) : std::string_view{};
    if (mode == "sysmem")
        return Mode::Sysmem;
    if (mode == "gmem")
        return Mode::Gmem;
    return Mode::Automatic;
}

uint64_t RenderBuffer::size() const noexcept { return lease_ ? length_ : allocation_ ? allocation_->length : 0; }
uint64_t RenderBuffer::gpu_address() const noexcept { return allocation_ ? allocation_->address + offset_ : 0; }
bool RenderBuffer::is_imported() const noexcept { return allocation_ && allocation_->imported; }
RenderBuffer RenderBuffer::suballocate(uint64_t offset, uint64_t length, std::shared_ptr<const void> lease) const
{
    if (!allocation_ || allocation_->imported || lease_ || !lease || !length ||
        offset > size() || length > size() - offset)
        throw std::invalid_argument("invalid Direct heap backing range");
    auto view = *this;
    view.offset_ = offset;
    view.length_ = length;
    view.lease_ = std::move(lease);
    return view;
}
Buffer RenderBuffer::compute_binding(Engine& engine, bool read_only, bool cached_import) const
{
    if (!allocation_)
        return {};
    if (lease_)
        return engine.borrow_buffer(gpu_address(), size(), std::make_shared<RenderBuffer>(*this), read_only);
    return engine.borrow_host_buffer(gpu_address(), size(), allocation_,
        cached_import ? allocation_->host : nullptr, read_only || allocation_->read_only);
}
std::span<std::byte> RenderBuffer::contents() const noexcept
{
    return allocation_ ? std::span(allocation_->cpu + offset_, size_t(size())) : std::span<std::byte>{};
}

gfx::ProgramInfo RenderPipeline::program(gfx::Program program) const
{
    if (!pipeline_)
        throw std::invalid_argument("empty render pipeline");
    return pipeline_->shaders->program(program);
}

void RenderEncoder::draw(vfd::Draw command, BufferView indices, BufferView indirect,
                         bool primitive_restart, bool provoking_vertex_last)
{
    if (!command.indirect && (!command.vertex_count || !command.instance_count))
        return;
    Draw draw = state_;
    draw.command = command;
    draw.index_buffer = std::move(indices);
    draw.indirect_args = std::move(indirect);
    draw.primitive_restart = primitive_restart;
    draw.provoking_vertex_last = provoking_vertex_last;
    draws_.push_back(std::move(draw));
}

std::span<const CommandInfo> RenderCommands::streams() const
{
    return commands_ ? std::span<const CommandInfo>(commands_->info) : std::span<const CommandInfo>{};
}

DirectRenderEngine::DirectRenderEngine(std::shared_ptr<a830::detail::Transport> transport, IovaWindow aperture)
    : device_(std::make_shared<Device>(std::move(transport), aperture))
{
}

DirectRenderEngine::DirectRenderEngine(mach_port_t connection, IovaWindow aperture)
    : DirectRenderEngine(a830::detail::borrow_iokit(connection), aperture)
{
}

DirectRenderEngine::DirectRenderEngine(SharedTransport transport, IovaWindow aperture)
    : DirectRenderEngine(a830::detail::make_callbacks(std::move(transport)), aperture)
{
}

DirectRenderEngine::~DirectRenderEngine() = default;

RenderBuffer DirectRenderEngine::allocate(size_t bytes) { return RenderBuffer(device_->allocate(bytes)); }
size_t DirectRenderEngine::max_buffer_length() const { return device_->memory->max_bo_bytes; }

RenderBuffer DirectRenderEngine::import(std::span<std::byte> pages, std::shared_ptr<const void> owner,
                                        bool read_only, uint64_t tag)
{
    return RenderBuffer(device_->allocate(pages.size(), pages, std::move(owner), read_only, tag));
}

RenderBuffer DirectRenderEngine::import_linear_image(std::span<std::byte> bytes, std::shared_ptr<const void> owner)
{
    return RenderBuffer(device_->allocate(bytes.size(), bytes, std::move(owner), false, 0, false, true));
}

RenderPipeline DirectRenderEngine::create_render_pipeline(const PipelineDescriptor& descriptor)
{
    CacheKey key;
    key.stage(descriptor.vertex, descriptor.vertex_constants, descriptor.vertex_links);
    key.stage(descriptor.fragment, descriptor.fragment_constants, descriptor.fragment_links);
    for (const auto format : descriptor.formats.color_formats)
        key.word(format);
    key.word(descriptor.formats.depth_format);
    key.word(descriptor.formats.samples);
    const auto digest = key.get(device_->memory->gpu);

    auto shaders = cached_pipeline(*device_, digest, false, [&] {
        const Specialization specialization(descriptor);
        return gfx::DirectGraphicsPipeline::compile(descriptor.vertex, descriptor.fragment, descriptor.formats);
    });
    return RenderPipeline(std::make_shared<Pipeline>(Pipeline{
        std::move(shaders), digest, descriptor.formats, descriptor.attributes, descriptor.layouts, descriptor.blend,
    }));
}

PipelineCacheStats DirectRenderEngine::cache_stats() const
{
    std::lock_guard lock(device_->cache_mutex);
    return device_->stats;
}

PipelineCacheStats DirectRenderEngine::try_cache_stats() const
{
    std::unique_lock lock(device_->cache_mutex, std::try_to_lock);
    return lock ? device_->stats : PipelineCacheStats{};
}

RenderCommands DirectRenderEngine::encode(const RenderEncoder& encoder)
{
    return encode_pass(encoder, true);
}

RenderCommands DirectRenderEngine::encode_pass(const RenderEncoder& encoder, bool allow_binning)
{
    RenderCommands result;
    result.commands_ = std::make_shared<Commands>();
    auto& commands = *result.commands_;
    commands.device = device_;
    auto pass = encoder.pass();
    commands.width = pass.width;
    commands.height = pass.height;
    auto native = native_pass(pass);
    const auto area = tiler::pass_detail::area(native);
    if (!tiler::plan(native))
        throw std::invalid_argument("invalid direct render pass");
    if (!area.width || !area.height)
        return result;

    std::vector<DrawScan> scans;
    scans.reserve(encoder.draws().size());
    for (const auto& draw : encoder.draws())
        scans.push_back(inspect_draw(*device_, commands, pass, draw));

    const auto mode = select_mode(pass, native, scans);
    stage_edges(*this, commands, pass, mode);
    const auto staged = native_pass(pass);
    native.colors = staged.colors;
    native.depth = staged.depth;
    native.stencil = staged.stencil;
    if (!allow_binning)
        native.binning = tiler::Binning::Disabled;
    if (!try_chunk(*device_, commands, pass, native, mode, encoder.draws(), scans)) {
        if (encoder.draws().empty())
            throw std::length_error("render clears exceed the PianoA830 IB or manifest capacity");
        split_pass(*this, *device_, commands, pass, native, mode, encoder.draws(), scans);
    }
    using namespace tiler::pass_detail;
    for (const auto& color : encoder.pass().colors) {
        if (!color)
            continue;
        const auto output = [&](const Surface& surface) {
            commands.colors.push_back({range(surface.storage), color->format, surface.row_pitch, surface.tiled});
        };
        if (stores(color->store))
            output(color->backing);
        if (resolves(color->store))
            output(color->resolve);
    }
    // VSC overflow is discovered after the render may have stored. Replaying
    // the whole pass without the visibility stream is safe only when its
    // original inputs remain intact and its shaders have no visible writes.
    if (commands.info.size() == 1 && commands.info.front().tiles.hw_binning &&
        std::ranges::none_of(scans, &DrawScan::shader_writes)) {
        const bool overwrites_input = std::ranges::any_of(surfaces(pass), [](const auto* att) {
            return att && att->load == tiler::LoadAction::Load && stores(att->store);
        });
        if (!overwrites_input)
            commands.replay = encoder;
    }
    return result;
}

uint64_t DirectRenderEngine::submit(const RenderCommands& commands, const PresentRequest* display)
{
    std::lock_guard order(device_->presentation_order);
    if (display && (!display->swap || !commands.commands_))
        throw std::invalid_argument("incomplete direct presentation request");
    std::optional<present::Plan> plan;
    Access source;
    uint64_t generation_before = 0;
    if (display) {
        source = commands.commands_->access(display->source, read);
        const auto memory = range(display->source);
        const auto& image = display->surface;
        if (image.alloc_size > memory.bytes || image.offset >= image.alloc_size)
            throw std::invalid_argument("presentation surface exceeds the rendered BO");
        const auto gpu_address = memory.iova + image.offset;
        const bool color_output = std::ranges::any_of(commands.commands_->colors, [&](const auto& color) {
            const bool bgra = color.format == rop::PixelFormat::BGRA8Unorm ||
                              color.format == rop::PixelFormat::BGRA8Unorm_sRGB;
            const bool half = color.format == rop::PixelFormat::RGBA16Float;
            return !color.tiled && color.range.iova == gpu_address &&
                color.row_pitch == image.bytes_per_row &&
                ((bgra && (image.pixel_format == present::kFourccBgra8 ||
                           image.pixel_format == present::kFourccBgra8Lossless)) ||
                 (half && image.pixel_format == present::kFourccRgba16f)) &&
                image.width <= commands.commands_->width && image.height <= commands.commands_->height;
        });
        if (!color_output)
            throw std::invalid_argument("presentation view does not match a stored or resolved color output");
        const bool written = std::ranges::any_of(commands.commands_->chunks, [&](const auto& chunk) {
            return std::ranges::any_of(chunk.accesses, [&](const auto& access) {
                return access.allocation == source.allocation && (access.flags & write);
            });
        });
        if (!written)
            throw std::invalid_argument("presentation source was not written by the render pass");
        generation_before = device_->surface_generation(*source.allocation);
        plan = present::plan(display->surface, display->scanout, display->gate);
        if (plan->action == present::Action::kRefused)
            throw std::invalid_argument(std::string(present::refusal_name(plan->refusal)));
    }
    uint64_t fence;
    try {
        fence = device_->execute(commands.commands_);
    } catch (const VisibilityOverflow&) {
        if (!commands.commands_->replay)
            throw;
        const auto replay = encode_pass(*commands.commands_->replay, false);
        fence = device_->execute(replay.commands_);
    }
    if (display) {
        auto gate = display->gate;
        const uint64_t generation = device_->surface_generation(*source.allocation);
        if (generation)
            gate.generation_verified = (generation >> 32) != (generation_before >> 32);
        plan = present::plan(display->surface, display->scanout, gate);
        if (display->presenter)
            display->presenter->execute(*plan, display->surface, display->source, display->scanout_buffer);
        display->swap(*plan, fence, display->source);
    }
    return fence;
}

uint64_t DirectRenderEngine::blit(const Blit& operation)
{
    return blit(std::span(&operation, 1));
}

bool Blit::needs_byte_copy() const
{
    if (!byte_granular || !source.buffer || !row_bytes || !rows)
        return false;
    const auto src = source.buffer.gpu_address() + source.offset;
    const auto dst = destination.buffer.gpu_address() + destination.offset;
    return (src | dst | row_bytes | source_pitch | destination_pitch) % 4 ||
           source_pitch > a830::blit::kMaxPitch || destination_pitch > a830::blit::kMaxPitch;
}

uint64_t DirectRenderEngine::blit(std::span<const Blit> operations)
{
    auto commands = std::make_shared<detail::Commands>();
    commands->device = device_;
    struct ByteCopy {
        std::shared_ptr<detail::Commands> preceding;
        std::span<const std::byte> source;
        std::span<std::byte> destination;
        uint32_t row_bytes, rows, src_pitch, dst_pitch;

        void execute() const
        {
            const auto src = reinterpret_cast<uintptr_t>(source.data());
            const auto dst = reinterpret_cast<uintptr_t>(destination.data());
            const bool alias = src <= dst ? dst - src < source.size() : src - dst < destination.size();
            // Snapshot overlapping rows before writing, including separate imports of the same host bytes.
            std::vector<std::byte> snapshot;
            if (alias) {
                snapshot.resize(uint64_t(row_bytes) * rows);
                for (uint64_t y = 0; y < rows; ++y)
                    std::memcpy(snapshot.data() + y * row_bytes, source.data() + y * src_pitch, row_bytes);
            }
            for (uint64_t y = 0; y < rows; ++y) {
                const auto* row = alias ? snapshot.data() + y * row_bytes : source.data() + y * src_pitch;
                std::memcpy(destination.data() + y * dst_pitch, row, row_bytes);
            }
        }
    };
    std::vector<ByteCopy> byte_copies;
    std::shared_ptr<Allocation> writeback;
    std::vector<Access> accesses;
    std::vector<a830::blit::BlitOp> copies;
    auto flush = [&] {
        if (copies.empty())
            return;
        accesses.push_back({writeback, write});
        a830::blit::BlitBatch batch{{}, std::move(copies), {writeback->address, 1}, 65536};
        for (const auto& access : accesses) {
            const auto& bo = *access.allocation;
            // Only complete dwords wholly within the logical allocation are legal.
            const auto start = (bo.address + 3) & ~UINT64_C(3);
            const auto end = (bo.address + bo.length) & ~UINT64_C(3);
            if (end <= start)
                throw std::invalid_argument("blit requires at least one complete dword");
            batch.buffers.push_back({start, end - start});
        }
        for (const auto& ib : a830::blit::encode_blit_batch(batch)) {
            auto command = device_->allocate(ib.size() * sizeof(uint32_t), {}, {}, false, 0, true);
            std::memcpy(command->cpu, ib.data(), ib.size() * sizeof(uint32_t));
            auto& chunk = commands->chunks.emplace_back();
            const Access primary{std::move(command), read};
            chunk.accesses = accesses;
            chunk.accesses.push_back(primary);
            finish_chunk(chunk, *device_->memory, primary, uint32_t(ib.size()));
        }
        copies.clear();
        accesses.clear();
    };

    // Keep room for the shared writeback BO and each chunk's primary IB.
    const auto capacity = std::min(uint32_t(NativeAdrenoAbiMaxBuffers), device_->manifest_capacity()) - 2;
    for (const auto& operation : operations) {
        if (!operation.row_bytes || !operation.rows)
            continue;
        const bool copy = bool(operation.source.buffer);
        const auto src = range(operation.source);
        const auto dst = range(operation.destination);
        const auto src_pitch = operation.source_pitch ? operation.source_pitch : operation.row_bytes;
        const auto dst_pitch = operation.destination_pitch ? operation.destination_pitch : operation.row_bytes;
        auto fits = [&](uint64_t bytes, uint32_t pitch) {
            return pitch >= operation.row_bytes && operation.row_bytes <= bytes &&
                   operation.rows - 1 <= (bytes - operation.row_bytes) / pitch;
        };
        if (!fits(dst.bytes, dst_pitch) || (copy && !fits(src.bytes, src_pitch)) ||
            (!copy && operation.rows != 1))
            throw std::invalid_argument("direct blit exceeds its buffer view");

        auto destination = commands->access(operation.destination, write);
        auto source = copy ? commands->access(operation.source, read) : Access{};
        if (operation.needs_byte_copy()) {
            flush();
            const auto src_bytes = uint64_t(operation.rows - 1) * src_pitch + operation.row_bytes;
            const auto dst_bytes = uint64_t(operation.rows - 1) * dst_pitch + operation.row_bytes;
            byte_copies.push_back({std::move(commands),
                operation.source.buffer.contents().subspan(operation.source.offset, src_bytes),
                operation.destination.buffer.contents().subspan(operation.destination.offset, dst_bytes),
                operation.row_bytes, operation.rows, src_pitch, dst_pitch});
            commands = std::make_shared<detail::Commands>();
            commands->device = device_;
            continue;
        }
        if (!writeback)
            writeback = device_->allocate(sizeof(uint32_t));
        auto adds = [&](const Access& access) {
            return access.allocation && std::ranges::find(accesses, access.allocation, &Access::allocation) == accesses.end();
        };
        const unsigned additional = unsigned(adds(destination)) +
                                    unsigned(source.allocation != destination.allocation && adds(source));
        if (additional > capacity - accesses.size())
            flush();
        merge_access(accesses, std::move(destination));
        if (copy)
            merge_access(accesses, std::move(source));

        using Kind = a830::blit::BlitKind;
        if (!copy) {
            copies.push_back({.kind = Kind::FillBuffer, .dst = dst.iova, .bytes = operation.row_bytes,
                              .value = uint32_t(operation.fill) * 0x01010101u});
        } else if (src_pitch == operation.row_bytes && dst_pitch == operation.row_bytes) {
            copies.push_back({.kind = Kind::CopyBuffer, .src = src.iova, .dst = dst.iova,
                              .bytes = uint64_t(operation.row_bytes) * operation.rows});
        } else {
            copies.push_back({.kind = Kind::CopyLinear2D, .src = src.iova, .dst = dst.iova,
                              .width_bytes = operation.row_bytes, .height = operation.rows,
                              .src_pitch = src_pitch, .dst_pitch = dst_pitch});
        }
    }
    flush();
    std::lock_guard order(device_->presentation_order);
    uint64_t fence = 0;
    for (const auto& copy : byte_copies) {
        // GPU retirement publishes imported writes before the CPU reads them.
        if (const auto completed = device_->execute(copy.preceding))
            fence = completed;
        copy.execute();
    }
    const auto completed = device_->execute(commands);
    return completed ? completed : fence;
}

bool DirectRenderEngine::lost() const
{
    std::lock_guard lock(device_->queue);
    return device_->lost;
}

} // namespace piano::a830::render
