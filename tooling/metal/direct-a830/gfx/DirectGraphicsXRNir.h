/* SPDX-License-Identifier: MIT */
#pragma once

#include "DirectGraphicsXR.h"
#include "nir_builder.h"

// Shared with the host differential test, which folds these NIR operations
// on the sampled UNORM values computed from a Gen8 texture descriptor.
static inline nir_def *
gfx_decode_xr(nir_builder *b, nir_def *value, enum gfx_xr_class format, bool gather, unsigned component)
{
    nir_def *sample = nir_f2f32(b, value);
    nir_def *color = nir_fadd_imm(b, nir_fmul_imm(b, sample, gfx_xr_scale(format)), gfx_xr_bias());
    if (gather) {
        // A gather returns four values of one component.
        if (component == 3)
            color = format == GFX_XR_BGR ? nir_imm_vec4(b, 1, 1, 1, 1) : nir_fsat(b, color);
    } else if (color->num_components == 4) {
        nir_def *alpha = format == GFX_XR_BGR ? nir_imm_float(b, 1) :
                                              nir_fsat(b, nir_channel(b, color, 3));
        color = nir_vector_insert_imm(b, color, alpha, 3);
    }
    return nir_f2fN(b, color, value->bit_size);
}

// UNORM interpolation commutes with the XR affine map. Decode at the
// texture instruction so user math, including conversion to half, sees XR.
static inline void
gfx_decode_xr_texture(nir_builder *b, nir_tex_instr *tex, enum gfx_xr_class format)
{
    if (nir_tex_instr_is_query(tex) || nir_alu_type_get_base_type(tex->dest_type) != nir_type_float)
        return;

    b->cursor = nir_after_instr(&tex->instr);
    nir_def *color = gfx_decode_xr(b, &tex->def, format, tex->op == nir_texop_tg4, tex->component);
    nir_def_rewrite_uses_after(&tex->def, color);
}
