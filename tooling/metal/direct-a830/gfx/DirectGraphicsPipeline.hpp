/* SPDX-License-Identifier: MIT */
#pragma once

#include <optional>

#include "../tex/DirectTextureDescriptors.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

struct gfx_air_resource;
namespace piano::a830 { struct FunctionConstant; }

namespace piano::a830::detail { class PacketWriter; }

namespace piano::a830::gfx {

struct ShaderSource {
    std::span<const uint8_t> bytes; // Compiled metallib or raw AIR.
    std::string_view entry;
    // Caller-owned; only read while compile() runs. These are the original
    // Metal values, including constants already folded out of the SPIR-V.
    std::span<const FunctionConstant> constants;
    // SHA-256 of bytes, borrowed from the parsed library that owns them, or null.
    const uint8_t* content_hash = nullptr;
};

struct Options {
    std::array<uint32_t, 8> color_formats{70}; // MTLPixelFormat, zero for an unused MRT.
    uint32_t depth_format = 0;
    uint32_t samples = 1;
    // Vertex amplification: the pipeline's maxVertexAmplificationCount (1: none) and the count
    // this pipeline is compiled for, the value its functions read as amplification_count.
    uint32_t amplification_max = 1;
    uint32_t amplification_count = 1;
};

struct GpuRange {
    uint64_t iova = 0;
    uint64_t bytes = 0;
};

enum class Program { RenderingVertex, BinningVertex, Fragment };
enum class Pass { Binning, Rendering };

struct Attribute {
    uint8_t index; // Metal [[attribute(n)]].
    uint8_t fetch_slot; // Dense hardware VFD input index.
    uint8_t regid;
    uint8_t components; // VFD destination write mask.
};

struct ProgramInfo {
    // Upload all of binary at a 128-byte-aligned IOVA. This span belongs to the pipeline.
    std::span<const uint32_t> binary;
    uint32_t instruction_units = 0;
    uint32_t const_vec4s = 0;
    uint32_t branchstack = 0;
    uint32_t full_registers = 0;
    uint32_t half_registers = 0;
    uint32_t wave_size = 0;
    uint64_t private_bytes = 0;
    std::vector<Attribute> attributes;
    uint8_t vertex_id_reg = 0xfc;
    uint8_t instance_id_reg = 0xfc;
    bool merged_registers = false;
    bool bindless = false;
    bool discard = false;
    bool depth_export = false;
    bool per_sample = false;
    // The fragment function exports [[color(0), index(1)]] (as output 1 of mrt_mask) and
    // attachment 0 is the pipeline's only one, so the Source1 blend factors may read it.
    bool second_output = false;
    uint8_t mrt_mask = 0;
};

enum class Interpolation : uint8_t { perspective, no_perspective, flat };

struct Varying {
    uint8_t slot, regid, components, location;
    Interpolation interpolation = Interpolation::perspective;
};

struct Linkage {
    std::vector<Varying> outputs;
    // Fragment inputs after specialization and dead-input elimination. Location
    // is the packed VPC component offset; components is the original mask.
    std::vector<Varying> inputs;
    uint8_t stride = 0;
    uint8_t fragment_components = 0;
    uint8_t position = 0xff;
    uint8_t point_size = 0xff;
    std::array<uint32_t, 8> interpolation{};
    std::array<uint32_t, 8> replacement{};
};

struct TextureBinding {
    const tex::TextureDescriptor* descriptor = nullptr;
    uint32_t levels = 1;
    uint32_t alpha_one = 0;
    uint32_t swizzle = 0xb1a; // Metal RGBA selectors red, green, blue, alpha.
    uint32_t format_word = 0; // Translator TexelFormat value when requested.
};

struct SamplerBinding {
    const tex::SamplerDescriptor* descriptor = nullptr;
    uint32_t runtime_word = 0; // Translator SamplerWord value when requested.
};

struct ArgumentDescriptor {
    uint64_t id;
    tex::TextureDescriptor descriptor;
    uint32_t flags;
};

struct StageBindings {
    std::array<GpuRange, 31> buffers;
    std::array<TextureBinding, 16> textures;
    std::array<SamplerBinding, 16> samplers;
    GpuRange constant_blob;
    uint32_t base_vertex = 0;
    uint32_t base_instance = 0;
    // The draw's vertex amplification: its id and its render target slice offset.
    uint32_t amplification_index = 0;
    uint32_t amplification_layer = 0;
    uint32_t layer_count = 1;   // the pass's render target array length
    std::array<std::vector<ArgumentDescriptor>, 2> indirect;
    // The resolved byte stride for each shader-pulled vertex buffer.
    std::array<std::optional<uint32_t>, 31> vertex_strides;
};

struct StageUpload {
    std::vector<uint32_t> data;
    std::vector<tex::TextureDescriptor> descriptors;
    struct Directory {
        struct Row { uint64_t id; uint32_t element, flags; };
        size_t dword;
        std::vector<Row> rows;
    };
    std::vector<Directory> directories;
    std::vector<uint32_t> null_images;
    uint32_t root_dword = UINT32_MAX, status_dword = UINT32_MAX;
    uint32_t buffer_mask = 0;
    uint32_t written_buffers = 0;
    // The function may store memory of its own (not the translator's no_memory_writes). A
    // root table (argument buffer) alone does not make a stage a writer.
    bool writes_memory = true;
};

struct ResidentStage {
    GpuRange binary;
    GpuRange data;
    GpuRange descriptors;
    GpuRange private_memory;
    GpuRange input_attachments;
};

struct DrawState {
    bool primitive_restart = false;
    bool provoking_vertex_last = false;
    bool alpha_to_coverage = false; // Reflects the caller's blend state for depth scheduling.
    bool force_late_depth = false;
};

// Compiles the linked AIR pair with the A830 Mesa ir3 backend.
// Callers own VFD source/fetch state, fixed-function raster/depth/blend state,
// resource lifetimes, uploads, memory coherency, and command submission.
struct FragmentEffects {
    bool late_depth;
    bool exports_stencil;
    bool exports_sample_mask;
};

class DirectGraphicsPipeline {
public:
    static DirectGraphicsPipeline compile(ShaderSource vertex, ShaderSource fragment,
                                          const Options& options = {});

    // Two class bits per Metal texture slot in vertex, fragment order.
    using TextureClasses = std::array<uint64_t, 2>;
    TextureClasses texture_mask() const;
    DirectGraphicsPipeline specialize_textures(TextureClasses classes) const;
    DirectGraphicsPipeline specialize_variant(TextureClasses classes, uint32_t ablate_mask) const;

    ProgramInfo program(Program program) const;
    const Linkage& linkage(Pass pass) const;
    std::span<const uint8_t> constant_blob(Program program) const;
    std::span<const gfx_air_resource> resources(Program program) const;
    StageUpload prepare(Program program, const StageBindings& bindings, bool trace_bindings = true) const;
    void trace_vertex_bindings(std::span<const GpuRange> buffers) const;
    bool can_bin() const;
    bool has_fragment() const;
    // The stage can store memory under some binding: a written buffer slot, or a root table its code
    // may store through (inspect_draw's writer test before any binding exists).
    bool may_store(Program program) const;
    uint32_t input_attachment_mask() const;

    // Returns pipeline state for the caller's binning_ib or draw_ib. Append
    // fetch state and the draw command in the same IB. The selected pass must
    // have its own uploaded shader binary; omit FS residency during binning.
    std::vector<uint32_t> emit(Pass pass, const ResidentStage& vertex,
                               const ResidentStage& fragment = {},
                               const DrawState& draw = {}) const;
    FragmentEffects fragment_effects(const DrawState& draw) const;
    void emit(detail::PacketWriter out, Pass pass, const ResidentStage& vertex,
              const ResidentStage& fragment, const DrawState& draw) const;
    bool validate(Pass pass, const ResidentStage& vertex, const ResidentStage& fragment,
                  const DrawState& draw, std::span<const uint32_t> words) const;

private:
    struct Impl;
    explicit DirectGraphicsPipeline(std::shared_ptr<const Impl> impl);
    std::shared_ptr<const Impl> impl_;
};

} // namespace piano::a830::gfx
