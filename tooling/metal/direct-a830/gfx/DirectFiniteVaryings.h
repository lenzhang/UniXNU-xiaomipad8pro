/* SPDX-License-Identifier: MIT */
/* Infinite varyings, for the graphics pipeline and its tests.
 *
 * Metal interpolates an infinite varying as the largest finite number of its sign, and hands a flat one on as
 * it is (measured on an M5 Pro). The A830's interpolator multiplies the infinity by weights that may be zero
 * or cancel, which makes a NaN of it. So the last stage before the rasterizer keeps what the fragment stage
 * interpolates finite, as TurnipMetal's compiler does. Only a side that can be infinite costs its
 * instruction. */
#pragma once

#include "nir_builder.h"
#include "nir_range_analysis.h"

#include <float.h>

/* The generic varyings a fragment stage interpolates (ir3_nir_lower_io has run). */
static inline uint64_t
direct_interpolated_varyings(nir_shader *fragment)
{
    uint64_t slots = 0;
    nir_foreach_block(block, nir_shader_get_entrypoint(fragment)) {
        nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic ||
                nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_interpolated_input)
                continue;
            const nir_io_semantics io = nir_intrinsic_io_semantics(nir_instr_as_intrinsic(instr));
            if (io.location >= VARYING_SLOT_VAR0 && io.location <= VARYING_SLOT_VAR31)
                slots |= BITFIELD64_RANGE(io.location, io.num_slots);
        }
    }
    return slots;
}

struct direct_finite_varyings {
    uint64_t slots;
    nir_fp_analysis_state classes;
};

static inline bool
direct_keep_finite(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
    struct direct_finite_varyings *state = data;
    if (intr->intrinsic != nir_intrinsic_store_output)
        return false;
    const nir_io_semantics io = nir_intrinsic_io_semantics(intr);
    if (!(state->slots & BITFIELD64_RANGE(io.location, io.num_slots)))
        return false;
    nir_def *value = intr->src[0].ssa;
    const double most = value->bit_size == 16 ? 65504.0 : FLT_MAX;
    nir_def *channels[NIR_MAX_VEC_COMPONENTS];
    bool changed = false;
    b->cursor = nir_before_instr(&intr->instr);
    for (unsigned i = 0; i < value->num_components; ++i) {
        const nir_scalar from = nir_scalar_resolved(value, i);
        const fp_class_mask can = nir_analyze_fp_class(&state->classes, from.def);
        channels[i] = nir_channel(b, value, i);
        if (can & FP_CLASS_POS_INF)
            channels[i] = nir_fmin(b, channels[i], nir_imm_floatN_t(b, most, value->bit_size));
        if (can & FP_CLASS_NEG_INF)
            channels[i] = nir_fmax(b, channels[i], nir_imm_floatN_t(b, -most, value->bit_size));
        changed |= can & FP_CLASS_ANY_INF;
    }
    if (changed)
        nir_src_rewrite(&intr->src[0], nir_vec(b, channels, value->num_components));
    return changed;
}

/* `last` is the vertex stage, or the evaluation stage behind a tessellator, after ir3_nir_lower_io. */
static inline void
direct_finite_varyings(nir_shader *last, uint64_t slots)
{
    if (!slots)
        return;
    nir_function_impl *impl = nir_shader_get_entrypoint(last);
    nir_metadata_require(impl, nir_metadata_control_flow);
    struct direct_finite_varyings state = {slots, nir_create_fp_analysis_state(impl)};
    nir_shader_intrinsics_pass(last, direct_keep_finite, nir_metadata_control_flow, &state);
    nir_free_fp_analysis_state(&state.classes);
}
