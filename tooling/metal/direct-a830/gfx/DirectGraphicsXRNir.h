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
    nir_def *linear = color;
    if (format & GFX_XR_SRGB) {
        // Extended sRGB is odd and preserves highlights above one. Alpha
        // remains linear. The texture unit must not decode biased codes.
        nir_def *a = nir_fabs(b, color);
        nir_def *low = nir_fmul_imm(b, a, 1.0f / 12.92f);
        nir_def *base = nir_fmul_imm(b, nir_fadd_imm(b, a, 0.055f), 1.0f / 1.055f);
        nir_def *high = nir_fpow(b, base, nir_imm_float(b, 2.4f));
        color = nir_fmul(b, nir_fsign(b, color),
                         nir_bcsel(b, nir_flt_imm(b, a, 0.04045f), low, high));
    }
    if (gather) {
        // A gather returns four values of one component.
        if (component == 3)
            color = (format & 3) == GFX_XR_BGR ? nir_imm_vec4(b, 1, 1, 1, 1) : nir_fsat(b, linear);
    } else if (color->num_components == 4) {
        nir_def *alpha = (format & 3) == GFX_XR_BGR ? nir_imm_float(b, 1) :
                                              nir_fsat(b, nir_channel(b, linear, 3));
        color = nir_vector_insert_imm(b, color, alpha, 3);
    }
    return nir_f2fN(b, color, value->bit_size);
}

// The affine XR transform commutes with interpolation. Direct binds
// predecoded RGBA16Float for filterable extended-sRGB images. Raw loads
// (including texel buffers) still require the transfer function here.
static inline void
gfx_decode_xr_texture(nir_builder *b, nir_tex_instr *tex, enum gfx_xr_class format)
{
    if (nir_tex_instr_is_query(tex) || nir_alu_type_get_base_type(tex->dest_type) != nir_type_float)
        return;

    b->cursor = nir_after_instr(&tex->instr);
    nir_def *color = gfx_decode_xr(b, &tex->def, format, tex->op == nir_texop_tg4, tex->component);
    nir_def_rewrite_uses_after(&tex->def, color);
}
