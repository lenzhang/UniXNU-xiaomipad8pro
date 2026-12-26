// SPDX-License-Identifier: MIT
#include "DirectPatchModel.hpp"

#include "../gfx/DirectGraphicsCompiler.h"

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_constant_expressions.h"
#include "ir3/ir3_shader.h"

#include <bit>
#include <cstring>
#include <stdexcept>

namespace piano::a830::model {
namespace {

[[noreturn]] void fail(const std::string& what) { throw std::runtime_error("patch model: " + what); }

using Value = std::array<nir_const_value, NIR_MAX_VEC_COMPONENTS>;

// One invocation of one shader.
struct Invocation {
    const nir_shader* nir;
    std::span<const uint32_t> block;
    std::span<const ModelMemory> memory;
    const ModelValues& inputs;
    std::array<float, 3> coordinate{};
    const ModelSampling* sampling = nullptr;
    ModelRun run{};

    std::vector<Value> values{};
    const nir_block* previous = nullptr;
    enum class Jump { none, leave, next, end } jump = Jump::none;
    unsigned steps = 0;

    static uint64_t bits(const nir_const_value& value, unsigned size) { return nir_const_value_as_uint(value, size); }
    static nir_const_value value(uint64_t raw, unsigned size) { return nir_const_value_for_raw_uint(raw, size); }

    const Value& operand(const nir_src& src) const { return values.at(src.ssa->index); }
    uint64_t scalar(const nir_src& src, unsigned component = 0) const
    {
        return bits(operand(src)[component], src.ssa->bit_size);
    }

    void execute()
    {
        const nir_function_impl* impl = nir_shader_get_entrypoint(nir);
        values.resize(impl->ssa_alloc);
        list(&impl->body);
    }

    void list(const exec_list* nodes)
    {
        foreach_list_typed(nir_cf_node, node, node, nodes) {
            if (jump != Jump::none)
                return;
            switch (node->type) {
            case nir_cf_node_block:
                block_of(nir_cf_node_as_block(node));
                break;
            case nir_cf_node_if: {
                const nir_if* branch = nir_cf_node_as_if(node);
                list(scalar(branch->condition) ? &branch->then_list : &branch->else_list);
                break;
            }
            case nir_cf_node_loop: {
                const nir_loop* loop = nir_cf_node_as_loop(node);
                if (nir_loop_has_continue_construct(loop))
                    fail("a loop with a continue construct");
                while (jump == Jump::none) {
                    list(&loop->body);
                    if (jump == Jump::next)
                        jump = Jump::none;
                }
                if (jump == Jump::leave)
                    jump = Jump::none;
                break;
            }
            default:
                fail("an unknown control flow node");
            }
        }
    }

    void block_of(const nir_block* current)
    {
        std::vector<std::pair<unsigned, Value>> merged;
        nir_foreach_phi(phi, const_cast<nir_block*>(current)) {
            bool found = false;
            nir_foreach_phi_src(src, phi) {
                if (src->pred == previous) {
                    merged.emplace_back(phi->def.index, operand(src->src));
                    found = true;
                }
            }
            if (!found)
                fail("a phi without the block executed before it");
        }
        for (const auto& [index, merged_value] : merged)
            values.at(index) = merged_value;
        previous = current;
        nir_foreach_instr(instr, current) {
            if (++steps > 1000000)
                fail("the shader does not end");
            switch (instr->type) {
            case nir_instr_type_phi: break;
            case nir_instr_type_undef: break; // Zero.
            case nir_instr_type_alu: alu(nir_instr_as_alu(instr)); break;
            case nir_instr_type_load_const: {
                const nir_load_const_instr* load = nir_instr_as_load_const(instr);
                std::copy_n(load->value, load->def.num_components, values.at(load->def.index).begin());
                break;
            }
            case nir_instr_type_tex: texture(nir_instr_as_tex(instr)); break;
            case nir_instr_type_intrinsic: intrinsic(nir_instr_as_intrinsic(instr)); break;
            case nir_instr_type_jump:
                switch (nir_instr_as_jump(instr)->type) {
                case nir_jump_break: jump = Jump::leave; break;
                case nir_jump_continue: jump = Jump::next; break;
                case nir_jump_return: case nir_jump_halt: jump = Jump::end; break;
                default: fail("an unknown jump");
                }
                return;
            default: fail("an unknown instruction type " + std::to_string(instr->type));
            }
        }
    }

    void alu(nir_alu_instr* instr)
    {
        const nir_op_info& info = nir_op_infos[instr->op];
        std::array<Value, NIR_ALU_MAX_INPUTS> sources{};
        std::array<nir_const_value*, NIR_ALU_MAX_INPUTS> pointers{};
        unsigned size = nir_alu_type_get_type_size(info.output_type) ? 0 : instr->def.bit_size;
        for (unsigned i = 0; i < info.num_inputs; ++i) {
            if (!size && !nir_alu_type_get_type_size(info.input_types[i]))
                size = instr->src[i].src.ssa->bit_size;
            const Value& from = operand(instr->src[i].src);
            for (unsigned c = 0; c < nir_ssa_alu_instr_src_components(instr, i); ++c)
                sources[i][c] = from[instr->src[i].swizzle[c]];
            pointers[i] = sources[i].data();
        }
        nir_eval_const_opcode(instr->op, values.at(instr->def.index).data(), nullptr, instr->def.num_components,
                              size ? size : 32, pointers.data(), nir->info.float_controls_execution_mode);
    }

    void texture(const nir_tex_instr* instr)
    {
        const int image = nir_tex_instr_src_index(instr, nir_tex_src_texture_handle);
        const int sampler = nir_tex_instr_src_index(instr, nir_tex_src_sampler_handle);
        if (!sampling || !sampling->sample || !sampling->size || image < 0 || instr->def.bit_size != 32)
            fail("a texture the test does not have");
        if (instr->op == nir_texop_txs && instr->def.num_components == 2) {
            const auto size = sampling->size(uint32_t(scalar(instr->src[image].src)));
            for (unsigned c = 0; c < 2; ++c)
                values.at(instr->def.index)[c] = value(size[c], 32);
            return;
        }
        const bool fetch = instr->op == nir_texop_txf;
        if (!fetch && ((instr->op != nir_texop_tex && instr->op != nir_texop_txl) || sampler < 0))
            fail("no model of texture operation " + std::to_string(instr->op));
        const auto sampled = sampling->sample(uint32_t(scalar(instr->src[image].src)),
            fetch ? std::nullopt : std::optional(uint32_t(scalar(instr->src[sampler].src))));
        for (unsigned c = 0; c < instr->def.num_components; ++c)
            values.at(instr->def.index)[c] = value(std::bit_cast<uint32_t>(sampled.at(c)), 32);
    }

    // The bytes of the bound memory at `address`; every load of the shader goes through here.
    uint64_t load(uint64_t address, unsigned bytes)
    {
        for (const auto& region : memory) {
            if (address < region.iova || address - region.iova > region.bytes.size() ||
                bytes > region.bytes.size() - (address - region.iova))
                continue;
            uint64_t raw = 0;
            std::memcpy(&raw, region.bytes.data() + (address - region.iova), bytes);
            ++run.loads;
            return raw;
        }
        char text[96];
        std::snprintf(text, sizeof(text), "a %u-byte load at %#llx, outside every buffer", bytes, (unsigned long long)address);
        fail(text);
    }

    void intrinsic(nir_intrinsic_instr* instr)
    {
        const nir_intrinsic_info& info = nir_intrinsic_infos[instr->intrinsic];
        Value* result = info.has_dest ? &values.at(instr->def.index) : nullptr;
        const unsigned count = info.has_dest ? instr->def.num_components : 0;
        const unsigned size = info.has_dest ? instr->def.bit_size : 0;
        const auto at = [&](unsigned offset_source) {
            const nir_io_semantics io = nir_intrinsic_io_semantics(instr);
            return std::pair{unsigned(io.location + scalar(instr->src[offset_source])), nir_intrinsic_component(instr)};
        };
        const auto input = [&](unsigned offset_source) {
            const auto [slot, component] = at(offset_source);
            for (unsigned c = 0; c < count; ++c) {
                const auto found = inputs.find({slot, component + c});
                if (found == inputs.end())
                    fail("an input nothing wrote: slot " + std::to_string(slot));
                (*result)[c] = value(found->second, size);
            }
        };
        switch (instr->intrinsic) {
        case nir_intrinsic_load_ubo: {
            // The stage's one uniform buffer is its driver block.
            const uint64_t offset = scalar(instr->src[1]);
            for (unsigned c = 0; c < count; ++c) {
                if (size != 32 || offset % 4 || offset / 4 + c >= block.size())
                    fail("a load outside the driver block");
                (*result)[c] = value(block[offset / 4 + c], 32);
            }
            break;
        }
        case nir_intrinsic_load_global:
        case nir_intrinsic_load_global_constant:
            for (unsigned c = 0; c < count; ++c)
                (*result)[c] = value(load(scalar(instr->src[0]) + c * size / 8, size / 8), size);
            break;
        case nir_intrinsic_load_input: input(0); break;
        case nir_intrinsic_load_per_vertex_input: input(1); break;
        case nir_intrinsic_load_tess_coord:
        case nir_intrinsic_load_tess_coord_xy:
            for (unsigned c = 0; c < count; ++c)
                (*result)[c] = value(std::bit_cast<uint32_t>(coordinate[c]), 32);
            break;
        case nir_intrinsic_load_output: {
            const auto [slot, component] = at(0);
            for (unsigned c = 0; c < count; ++c)
                (*result)[c] = value(run.outputs[{slot, component + c}], size);
            break;
        }
        case nir_intrinsic_store_output: {
            const auto [slot, component] = at(1);
            const nir_src& from = instr->src[0];
            for (unsigned c = 0; c < from.ssa->num_components; ++c)
                if (nir_intrinsic_write_mask(instr) >> c & 1)
                    run.outputs[{slot, component + c}] = uint32_t(scalar(from, c));
            break;
        }
        case nir_intrinsic_bindless_resource_ir3:
            if (nir_intrinsic_desc_set(instr))
                fail("a heap that is not the vertex function's");
            (*result)[0] = value(scalar(instr->src[0]), size);
            break;
        case nir_intrinsic_load_view_index: (*result)[0] = value(0, size); break; // No pass here has views.
        case nir_intrinsic_barrier: break;
        // The subgroup of one invocation, lane 0.
        case nir_intrinsic_load_subgroup_invocation: (*result)[0] = value(0, size); break;
        case nir_intrinsic_elect: (*result)[0] = value(1, size); break;
        case nir_intrinsic_ballot:
            for (unsigned c = 0; c < count; ++c)
                (*result)[c] = value(!c && scalar(instr->src[0]), size);
            break;
        case nir_intrinsic_vote_any:
        case nir_intrinsic_vote_all:
        case nir_intrinsic_reduce:
        case nir_intrinsic_reduce_clusters_ir3:
        case nir_intrinsic_inclusive_scan:
        case nir_intrinsic_inclusive_scan_clusters_ir3:
        case nir_intrinsic_read_first_invocation:
        case nir_intrinsic_read_invocation_cond_ir3:
            *result = operand(instr->src[0]);
            break;
        case nir_intrinsic_exclusive_scan:
        case nir_intrinsic_exclusive_scan_clusters_ir3:
            for (unsigned c = 0; c < count; ++c)
                (*result)[c] = nir_alu_binop_identity(nir_op(nir_intrinsic_reduction_op(instr)), size);
            break;
        case nir_intrinsic_read_invocation:
        case nir_intrinsic_shuffle:
        case nir_intrinsic_rotate:
        case nir_intrinsic_shuffle_xor:
        case nir_intrinsic_shuffle_xor_uniform_ir3:
        case nir_intrinsic_shuffle_up_uniform_ir3:
        case nir_intrinsic_shuffle_down_uniform_ir3:
            if (scalar(instr->src[1]))
                fail("a value of another lane");
            *result = operand(instr->src[0]);
            break;
        default: fail(std::string("no model of ") + info.name);
        }
    }
};

} // namespace

struct PatchModel::Native {
    gfx_native* pipeline = nullptr;
    const char* error = nullptr;
    ~Native()
    {
        if (pipeline)
            gfx_free_native(pipeline);
    }
};

PatchModel::PatchModel(std::span<const uint8_t> library, const std::string& vertex, const std::string& fragment,
                       const gfx::Options& options)
    : native_(std::make_unique<Native>())
{
    const auto& state = options.tessellation;
    gfx_air_tessellation tessellation{
        .max_factor = state.max_factor, .partition_mode = state.partition_mode,
        .factor_step_function = state.factor_step_function, .output_winding = state.output_winding,
        .control_point_index_type = state.control_point_index_type, .factor_scale = state.factor_scale};
    for (size_t i = 0; i < state.attributes.size(); ++i) {
        const auto& [format, offset, buffer] = state.attributes[i];
        tessellation.layout.attributes[i] = {format, offset, buffer};
        const auto& [stride, step_function, step_rate] = state.buffers[i];
        tessellation.layout.buffers[i] = {stride, step_function, step_rate};
    }
    gfx_air_options air{.samples = options.samples, .depth_format = options.depth_format,
                        .amplification_max = options.amplification_max,
                        .amplification_count = options.amplification_count, .tessellation = &tessellation};
    std::ranges::copy(options.color_formats, air.color_formats);
    const auto consume = [](void* context, const gfx_air_stage* const* stages) {
        auto& native = *static_cast<Native*>(context);
        const uint64_t classes[2] = {};
        native.pipeline = gfx_compile_native(stages, classes, &native.error);
        return native.pipeline ? 0 : -1;
    };
    char error[1024] = {};
    if (gfx_translate_air(library.data(), library.size(), library.data(), library.size(), vertex.c_str(),
                          fragment.c_str(), &air, consume, native_.get(), error, sizeof(error)))
        fail(native_->error ? native_->error : error);
}

PatchModel::~PatchModel() = default;

PatchLevels PatchModel::hull(uint32_t position, uint32_t instance, std::span<const uint32_t> block,
                             std::span<const ModelMemory> memory) const
{
    // The patch's vertex stage hands on the two indices the hardware gives it.
    const ModelValues inputs{{{VARYING_SLOT_VAR0, 0}, position}, {{VARYING_SLOT_VAR1, 0}, instance}};
    Invocation hull{.nir = gfx_patch_stage(native_->pipeline, GFX_HULL)->shader->nir, .block = block,
                    .memory = memory, .inputs = inputs};
    hull.execute();
    PatchLevels result{.loads = hull.run.loads};
    for (const auto& [at, bits] : hull.run.outputs) {
        if (at.first == VARYING_SLOT_TESS_LEVEL_OUTER)
            result.outer.at(at.second) = std::bit_cast<float>(bits);
        else if (at.first == VARYING_SLOT_TESS_LEVEL_INNER)
            result.inner.at(at.second) = std::bit_cast<float>(bits);
        else
            result.patch.insert({at, bits});
    }
    return result;
}

ModelRun PatchModel::domain(const PatchLevels& patch, std::array<float, 3> at, std::span<const uint32_t> block,
                            std::span<const ModelMemory> memory, const ModelSampling& sampling) const
{
    Invocation domain{.nir = gfx_vertex(native_->pipeline, 0)->shader->nir, .block = block, .memory = memory,
                      .inputs = patch.patch, .coordinate = at, .sampling = &sampling};
    domain.execute();
    return std::move(domain.run);
}

} // namespace piano::a830::model
