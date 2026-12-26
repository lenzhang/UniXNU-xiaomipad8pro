/* SPDX-License-Identifier: MIT */
/* [[barycentric_coord]] on ir3, for the graphics pipeline and its tests.
 *
 * The weights the interpolator has belong to the corners of the triangle in the rasterizer's order. That
 * order keeps the vertices' direction but may start at any of the three, and which one differs from triangle
 * to triangle. Metal's weights belong to the vertices in the draw's order. So the vertex stage of a pipeline
 * whose fragment stage reads them hands over a number of each vertex, twice: read flat it is the first
 * vertex's, and read at each corner it tells where the first vertex is. An input's value at a corner is its
 * interpolation at that corner's weights, 0 and 1. */
#pragma once

#include "nir_builder.h"

/* The two varyings of the vertex number. */
struct direct_vertex_number {
    uint8_t flat, corners;   /* slots, 0 without barycentrics */
};

/* Weights of the vertices in the draw's order from those of the corners, `ij` the second and third corner's.
 * The numbers are vec2, exact in a float; the interpolated ones may be off by rounding, so the nearest wins. */
static inline nir_def *
direct_vertex_weights(nir_builder *b, nir_def *ij, nir_def *first, nir_def *const corner[3])
{
    nir_def *away[3];
    for (unsigned i = 0; i < 3; ++i) {
        nir_def *delta = nir_fabs(b, nir_fsub(b, corner[i], first));
        away[i] = nir_fadd(b, nir_channel(b, delta, 0), nir_channel(b, delta, 1));
    }
    nir_def *y = nir_channel(b, ij, 0), *z = nir_channel(b, ij, 1);
    nir_def *x = nir_fsub(b, nir_fsub_imm(b, 1.0, y), z);
    nir_def *second = nir_flt(b, away[1], nir_fmin(b, away[0], away[2]));
    nir_def *third = nir_flt(b, away[2], nir_fmin(b, away[0], away[1]));
    return nir_bcsel(b, second, nir_vec3(b, y, z, x), nir_bcsel(b, third, nir_vec3(b, z, x, y), nir_vec3(b, x, y, z)));
}

static inline bool
direct_reads_weight(const nir_intrinsic_instr *intr)
{
    switch (intr->intrinsic) {
    case nir_intrinsic_load_barycentric_coord_pixel:
    case nir_intrinsic_load_barycentric_coord_centroid:
    case nir_intrinsic_load_barycentric_coord_sample:
    case nir_intrinsic_load_barycentric_coord_at_sample:
    case nir_intrinsic_load_barycentric_coord_at_offset: return true;
    default: return false;
    }
}

/* The corners' weights for one such read, by the kind of interpolation it asks for. */
static inline nir_def *
direct_corner_weights(nir_builder *b, const nir_intrinsic_instr *intr)
{
    const enum glsl_interp_mode mode = nir_intrinsic_interp_mode(intr);
    switch (intr->intrinsic) {
    case nir_intrinsic_load_barycentric_coord_centroid: return nir_load_barycentric_centroid(b, 32, .interp_mode = mode);
    case nir_intrinsic_load_barycentric_coord_sample: return nir_load_barycentric_sample(b, 32, .interp_mode = mode);
    case nir_intrinsic_load_barycentric_coord_at_sample:
        return nir_load_barycentric_at_sample(b, 32, intr->src[0].ssa, .interp_mode = mode);
    case nir_intrinsic_load_barycentric_coord_at_offset:
        return nir_load_barycentric_at_offset(b, 32, intr->src[0].ssa, .interp_mode = mode);
    default: return nir_load_barycentric_pixel(b, 32, .interp_mode = mode);
    }
}

static inline bool
direct_reads_weights(nir_shader *nir)
{
    nir_foreach_block(block, nir_shader_get_entrypoint(nir))
        nir_foreach_instr(instr, block)
            if (instr->type == nir_instr_type_intrinsic && direct_reads_weight(nir_instr_as_intrinsic(instr)))
                return true;
    return false;
}

/* Two generic varyings that neither stage uses, the last ones; false without two. */
static inline bool
direct_vertex_number_slots(uint64_t used, struct direct_vertex_number *number)
{
    uint8_t slots[2] = {0};
    unsigned count = 0;
    for (unsigned slot = VARYING_SLOT_VAR31; slot >= VARYING_SLOT_VAR0 && count < 2; --slot)
        if (!(used & BITFIELD64_BIT(slot)))
            slots[count++] = slot;
    *number = (struct direct_vertex_number){slots[1], slots[0]};
    return count == 2;
}

/* Both after the stages' own inputs and outputs have their places (ir3_nir_lower_io). */
static inline void
direct_number_vertices(nir_shader *vertex, struct direct_vertex_number number)
{
    nir_function_impl *impl = nir_shader_get_entrypoint(vertex);
    nir_builder b = nir_builder_at(nir_after_impl(impl));
    nir_def *value;
    if (vertex->info.stage == MESA_SHADER_TESS_EVAL) {   /* the corners of one of its triangles are different places */
        value = nir_trim_vector(&b, nir_load_tess_coord(&b), 2);
    } else {
        nir_def *id = nir_load_vertex_id(&b);
        value = nir_u2f32(&b, nir_vec2(&b, nir_iand_imm(&b, id, 0xffff), nir_ushr_imm(&b, id, 16)));
    }
    const uint8_t slots[2] = {number.flat, number.corners};
    for (unsigned i = 0; i < 2; ++i)
        nir_store_output(&b, value, nir_imm_int(&b, 0), .base = vertex->num_outputs++, .write_mask = 3,
                         .src_type = nir_type_float32, .io_semantics = {.location = slots[i], .num_slots = 1});
    nir_progress(true, impl, nir_metadata_control_flow);
    nir_shader_gather_info(vertex, impl);
}

struct direct_weight_reads {
    struct direct_vertex_number number;
    unsigned base;
};

static inline bool
direct_take_weights(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
    const struct direct_weight_reads *reads = data;
    if (!direct_reads_weight(intr))
        return false;
    b->cursor = nir_before_instr(&intr->instr);
    nir_def *ij = direct_corner_weights(b, intr);
    nir_def *zero = nir_imm_int(b, 0);
    nir_def *first = nir_load_input(b, 2, 32, zero, .base = reads->base, .dest_type = nir_type_float32,
                                    .io_semantics = {.location = reads->number.flat, .num_slots = 1});
    nir_def *corner[3];
    for (unsigned i = 0; i < 3; ++i)
        corner[i] = nir_load_interpolated_input(b, 2, 32, nir_imm_vec2(b, i == 1, i == 2), zero, .base = reads->base + 1,
            .dest_type = nir_type_float32, .io_semantics = {.location = reads->number.corners, .num_slots = 1});
    nir_def_replace(&intr->def, direct_vertex_weights(b, ij, first, corner));
    return true;
}

static inline void
direct_weights_of_vertices(nir_shader *fragment, struct direct_vertex_number number)
{
    struct direct_weight_reads reads = {number, fragment->num_inputs};
    fragment->num_inputs += 2;
    nir_shader_intrinsics_pass(fragment, direct_take_weights, nir_metadata_control_flow, &reads);
    nir_shader_gather_info(fragment, nir_shader_get_entrypoint(fragment));
}
