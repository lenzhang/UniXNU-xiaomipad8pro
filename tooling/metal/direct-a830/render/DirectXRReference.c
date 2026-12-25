/* SPDX-License-Identifier: MIT */
#include "../gfx/DirectGraphicsXRNir.h"
#include "compiler/glsl_types.h"

// Evaluate the production NIR on constant UNORM fetches. The mock checks
// actual ir3 emission and residency separately, without executing an ISA.
bool piano_test_xr_fold(enum gfx_xr_class format, float *samples, unsigned count);
bool piano_test_video_fold(unsigned video, float *samples, unsigned count);
bool piano_test_xr_output_fold(unsigned range, bool written, float *colors);
bool piano_test_extended_blend(const struct gfx_extended_output *out, const float *values, float *result);

static nir_def *
vec4(nir_builder *b, const float *v)
{
    return nir_imm_vec4(b, v[0], v[1], v[2], v[3]);
}

// The blend an extended-range attachment's fragment stage does. values: source, source 1, destination, blend colour.
bool
piano_test_extended_blend(const struct gfx_extended_output *out, const float *values, float *result)
{
    glsl_type_singleton_init_or_ref();
    const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "extended blend");
    nir_def *color = gfx_blend_extended(&b, out, vec4(&b, values), vec4(&b, values + 4), vec4(&b, values + 8),
                                        vec4(&b, values + 12));
    nir_store_output(&b, color, nir_imm_int(&b, 0));
    while (nir_opt_constant_folding(b.shader)) {}
    const nir_const_value *folded = NULL;
    nir_foreach_block(block, b.impl)
        nir_foreach_instr(instr, block)
            if (instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_store_output)
                folded = nir_src_as_const_value(nir_instr_as_intrinsic(instr)->src[0]);
    for (unsigned c = 0; folded && c < 4; ++c)
        result[c] = folded[c].f32;
    ralloc_free(b.shader);
    glsl_type_singleton_decref();
    return folded != NULL;
}

// output: -1, or a gfx_extended_range, plus 8 for a colour that is only written.
static bool
fold(enum gfx_xr_class format, unsigned video, int output, float *samples, unsigned count)
{
    glsl_type_singleton_init_or_ref();
    const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "xr10");
    for (unsigned i = 0; i < count; ++i) {
        const float *v = samples + i * 4;
        nir_def *input = nir_imm_vec4(&b, v[0], v[1], v[2], v[3]);
        nir_def *color = output >= 0 ? gfx_clamp_extended(&b, input, 0, output & 7, output & 8)
                       : video ? gfx_convert_video(&b, nir_channel(&b, input, 0), nir_channel(&b, input, 1),
                                                   nir_channel(&b, input, 2), video)
                               : gfx_decode_xr(&b, input, format, false, 0);
        nir_store_output(&b, color, nir_imm_int(&b, 0));
    }
    while (nir_opt_constant_folding(b.shader)) {}
    unsigned folded = 0;
    nir_foreach_block(block, b.impl) {
        nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
                continue;
            nir_intrinsic_instr *store = nir_instr_as_intrinsic(instr);
            if (store->intrinsic != nir_intrinsic_store_output)
                continue;
            const nir_const_value *v = nir_src_as_const_value(store->src[0]);
            if (!v || folded >= count)
                break;
            for (unsigned c = 0; c < 4; ++c)
                samples[4 * folded + c] = v[c].f32;
            ++folded;
        }
    }
    ralloc_free(b.shader);
    glsl_type_singleton_decref();
    return folded == count;
}

bool
piano_test_xr_fold(enum gfx_xr_class format, float *samples, unsigned count)
{
    return fold(format, 0, -1, samples, count);
}

// Samples are (Cr, Y, Cb, one), what the texture unit returns.
bool
piano_test_video_fold(unsigned video, float *samples, unsigned count)
{
    return fold(GFX_XR_NONE, video, -1, samples, count);
}

// Fragment colours for an extended-range attachment, as the blend gets them.
bool
piano_test_xr_output_fold(unsigned range, bool written, float *colors)
{
    return fold(GFX_XR_NONE, 0, range | (written ? 8 : 0), colors, 1);
}
