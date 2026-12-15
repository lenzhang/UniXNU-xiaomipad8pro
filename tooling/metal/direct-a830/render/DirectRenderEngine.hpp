/* SPDX-License-Identifier: MIT */
#pragma once

#include "../gfx/DirectGraphicsPipeline.hpp"
#include "../piano_a830_direct.hpp"
#include "../present/DirectScanoutPlanner.hpp"
#include "../rop/DirectRopStatePm4.hpp"
#include "../tiler/DirectGmemTiler.hpp"
#include "../vfd/DirectVfdPm4.hpp"

#include <functional>
#include <variant>

namespace piano::a830 {
namespace detail { class Transport; }
namespace present { class DirectScanoutPresenter; }

namespace render {

enum class Mode { Automatic, Sysmem, Gmem };
bool enabled() noexcept;
Mode environment_mode() noexcept;

namespace detail {
struct Allocation;
struct Device;
struct Pipeline;
struct Commands;
}

class RenderBuffer {
public:
    RenderBuffer() = default;
    explicit operator bool() const noexcept { return bool(allocation_); }
    uint64_t size() const noexcept;
    uint64_t gpu_address() const noexcept;
    bool is_imported() const noexcept;
    std::span<std::byte> contents() const noexcept;
    Buffer compute_binding(Engine& engine, bool read_only = false, bool cached_import = true) const;
    RenderBuffer suballocate(uint64_t offset, uint64_t length, std::shared_ptr<const void> lease) const;

private:
    explicit RenderBuffer(std::shared_ptr<detail::Allocation> allocation)
        : allocation_(std::move(allocation)) {}
    std::shared_ptr<detail::Allocation> allocation_;
    std::shared_ptr<const void> lease_;
    uint64_t offset_ = 0, length_ = 0;
    friend class DirectRenderEngine;
    friend struct detail::Commands;
};

struct BufferView {
    RenderBuffer buffer;
    uint64_t offset = 0;
    uint64_t length = 0; // Zero selects the rest of the buffer.
};

struct Blit {
    BufferView source, destination;
    uint32_t row_bytes, rows = 1, source_pitch = 0, destination_pitch = 0;
    uint8_t fill = 0; // Only used when source is absent.
    bool byte_granular = false;
    bool needs_byte_copy() const;
};

struct SurfaceFlags {
    BufferView storage;
    uint32_t row_pitch = 0;
    uint64_t layer_stride = 0;
};

struct Surface {
    BufferView storage;
    uint32_t row_pitch = 0;
    uint64_t layer_stride = 0;
    bool tiled = false;
    std::optional<SurfaceFlags> flags; // UBWC metadata for a SYSMEM color or depth view.
    uint64_t layer_bytes = 0; // Zero means the view and stride are the only bounds.
};

struct Attachment {
    rop::PixelFormat format = rop::PixelFormat::Invalid;
    tiler::LoadAction load = tiler::LoadAction::DontCare;
    tiler::StoreAction store = tiler::StoreAction::DontCare;
    Surface backing;
    Surface resolve;
    std::array<uint32_t, 4> clear{}; // Native RB_RESOLVE_CLEAR_COLOR, in RGBA order.
    uint8_t clear_mask = 15;
    uint8_t store_mask = 3, resolve_mask = 3; // Z24S8 depth and stencil bits.
    Surface stencil_resolve;
};

struct RenderPass {
    uint32_t width = 0, height = 0, layers = 1, samples = 1;
    std::array<std::optional<Attachment>, 8> colors;
    std::optional<Attachment> depth, stencil;
    std::optional<tiler::Rect> render_area;
    Mode mode = Mode::Automatic;
    bool latency_sensitive = false;
    bool prefer_gmem = false;
};

struct VertexAttribute {
    vfd::VertexFormat format = vfd::VertexFormat::kInvalid;
    uint32_t offset = 0;
    uint32_t buffer_index = 0;
};

struct VertexLayout {
    uint32_t stride = 0;
    vfd::StepFunction step = vfd::StepFunction::PerVertex;
    uint32_t step_rate = 1;
};

struct PipelineDescriptor {
    gfx::ShaderSource vertex, fragment;
    std::span<const FunctionConstant> vertex_constants, fragment_constants;
    gfx::Options formats;
    std::array<VertexAttribute, vfd::kMaxAttributes> attributes;
    std::array<VertexLayout, vfd::kMaxBindings> layouts;
    rop::BlendState blend;
    std::span<const LinkedAirFunction> vertex_links, fragment_links;
};

class RenderPipeline {
public:
    RenderPipeline() = default;
    explicit operator bool() const noexcept { return bool(pipeline_); }
    gfx::ProgramInfo program(gfx::Program program) const;

private:
    explicit RenderPipeline(std::shared_ptr<const detail::Pipeline> pipeline)
        : pipeline_(std::move(pipeline)) {}
    std::shared_ptr<const detail::Pipeline> pipeline_;
    friend class DirectRenderEngine;
    friend struct detail::Commands;
};

struct SampledTexture {
    BufferView storage;
    tex::TextureLayout layout;
    tex::TextureView view;
    uint32_t format_word = 0;
};

struct SampledTexelBuffer {
    BufferView storage;
    tex::TypedBufferView view;
    uint32_t format_word = 0;
};

using SampledResource = std::variant<SampledTexture, SampledTexelBuffer>;

struct IndirectResources {
    struct Image { uint64_t id; SampledTexture texture; uint32_t flags; };
    std::vector<BufferView> buffers;
    std::vector<Image> images;
    std::vector<gfx::ArgumentDescriptor> samplers;
};

struct StageResources {
    std::array<BufferView, buffer_slots> buffers;
    std::array<std::optional<SampledResource>, 16> textures;
    std::array<std::optional<tex::SamplerSpec>, 16> samplers;
    std::array<uint32_t, 16> sampler_words{};
    std::shared_ptr<const IndirectResources> indirect;
};

struct DynamicState {
    std::optional<rop::Viewport> viewport;
    std::optional<rop::ScissorRect> scissor;
    rop::RasterizerState rasterizer;
    rop::DepthStencilState depth_stencil{.depth_write_enabled = false};
    uint8_t stencil_reference = 0, back_stencil_reference = 0;
    std::array<float, 4> blend_color{};
};

struct Draw {
    RenderPipeline pipeline;
    StageResources vertex, fragment;
    DynamicState state;
    vfd::Draw command;
    BufferView index_buffer, indirect_args;
    bool primitive_restart = true;
    bool provoking_vertex_last = true;
};

// Mutable Metal encoder state. Every draw retains a snapshot of its bindings.
class RenderEncoder {
public:
    explicit RenderEncoder(RenderPass pass) : pass_(std::move(pass)) {}
    void set_pipeline(RenderPipeline pipeline) { state_.pipeline = std::move(pipeline); }
    StageResources& vertex() { return state_.vertex; }
    StageResources& fragment() { return state_.fragment; }
    DynamicState& state() { return state_.state; }
    // Indirect arguments use the full 16- or 20-byte Metal records.
    // The caller supplies fetch bounds (count, instance count, max index)
    // for GPU-generated arguments.
    void draw(vfd::Draw command, BufferView indices = {}, BufferView indirect = {},
              bool primitive_restart = true, bool provoking_vertex_last = true);
    const RenderPass& pass() const { return pass_; }
    std::span<const Draw> draws() const { return draws_; }

private:
    RenderPass pass_;
    Draw state_;
    std::vector<Draw> draws_;
    friend class DirectRenderEngine;
};

struct PipelineCacheStats {
    uint64_t hits = 0, compilations = 0, translations = 0;
};

struct CommandInfo {
    Mode mode = Mode::Sysmem;
    tiler::Plan tiles;
    std::vector<uint32_t> binning, rendering, primary;
    uint32_t manifest_entries = 0, submit_buffers = 0;
};

class RenderCommands {
public:
    std::span<const CommandInfo> streams() const;

private:
    std::shared_ptr<detail::Commands> commands_;
    friend class DirectRenderEngine;
};

// The renderer supplies a fenced source BO and the planner's flip/compute
// decision. The display owner supplies the lease, flip and scanout mapping.
struct PresentRequest {
    BufferView source;
    present::Surface surface;
    present::Scanout scanout;
    present::FlipGate gate;
    std::function<void(const present::Plan&, uint64_t fence, const BufferView&)> swap;
    present::DirectScanoutPresenter* presenter = nullptr;
    Buffer scanout_buffer;
};

class DirectRenderEngine {
public:
    DirectRenderEngine(std::shared_ptr<a830::detail::Transport> transport, IovaWindow aperture);
    DirectRenderEngine(mach_port_t connection, IovaWindow aperture);
    DirectRenderEngine(SharedTransport transport, IovaWindow aperture);
    ~DirectRenderEngine();
    DirectRenderEngine(const DirectRenderEngine&) = delete;
    DirectRenderEngine& operator=(const DirectRenderEngine&) = delete;

    // The aperture is reserved exclusively for this engine. CPU callers
    // synchronize access to buffers with encode/submit and the display lease.
    RenderBuffer allocate(size_t bytes);
    size_t max_buffer_length() const;
    RenderBuffer import(std::span<std::byte> pages, std::shared_ptr<const void> owner,
                        bool read_only = false, uint64_t cpu_tag = 0);
    RenderBuffer import_linear_image(std::span<std::byte> bytes, std::shared_ptr<const void> owner);
    // Prepare an exact-tail A8 sample. The caller executes the returned copy
    // after producer retirement and before sampling the replacement view.
    std::optional<Blit> stage_a8(SampledTexture& texture);
    RenderPipeline create_render_pipeline(const PipelineDescriptor& descriptor);
    PipelineCacheStats cache_stats() const;
    PipelineCacheStats try_cache_stats() const;
    RenderCommands encode(const RenderEncoder& encoder);
    // Synchronously retires all chunks. The queue owner may call this from its
    // command-buffer worker. A swap callback runs in queue order and must
    // not reenter submit on this engine. Returns the final ABI fence or zero
    // for a no-op.
    uint64_t submit(const RenderCommands& commands, const PresentRequest* display = nullptr);
    uint64_t blit(const Blit& operation);
    uint64_t blit(std::span<const Blit> operations);
    bool lost() const;

private:
    uint64_t blit_locked(std::span<const Blit> operations);
    RenderCommands encode_pass(const RenderEncoder& encoder, bool allow_binning);
    std::shared_ptr<detail::Device> device_;
};

} // namespace render
} // namespace piano::a830
