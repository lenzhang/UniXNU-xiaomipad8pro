/* SPDX-License-Identifier: MIT */
#pragma once

#include "DirectGraphicsXR.h"
#include "DirectVideoConversion.h"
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

// A fragment colour (its channels from `first` on) in the range an extended-range attachment holds.
static inline nir_def *
gfx_clamp_extended(nir_builder *b, nir_def *value, unsigned first, bool srgb)
{
    nir_def *channels[4];
    for (unsigned i = 0; i < value->num_components; ++i) {
        nir_def *x = nir_channel(b, value, i);
        channels[i] = first + i == 3 ? nir_fsat(b, x) :
            nir_fmin(b, nir_fmax(b, x, nir_imm_floatN_t(b, gfx_xr_minimum(srgb), x->bit_size)),
                     nir_imm_floatN_t(b, gfx_xr_maximum(srgb), x->bit_size));
    }
    return nir_vec(b, channels, value->num_components);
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

// The texture unit returns (Cr, Y, Cb, 1) for every YCbCr format here (the format swizzle Turnip gives
// VK_FORMAT_G8_B8R8_2PLANE_420_UNORM). The conversion follows filtering, clamps, and the sRGB twins
// decode their transfer function last, as measured on Apple's device.
static inline nir_def *
gfx_convert_video(nir_builder *b, nir_def *cr, nir_def *y, nir_def *cb, unsigned video)
{
    float rows[3][4];
    gfx_video_rows(video & GFX_VIDEO_MATRIX, 0, rows);
    nir_def *channels[4];
    for (unsigned i = 0; i < 3; ++i) {
        nir_def *sum = nir_fadd_imm(b, nir_fmul_imm(b, y, rows[i][0]), rows[i][3]);
        sum = nir_fadd(b, sum, nir_fmul_imm(b, cb, rows[i][1]));
        sum = nir_fsat(b, nir_fadd(b, sum, nir_fmul_imm(b, cr, rows[i][2])));
        if (video & GFX_VIDEO_SRGB) {
            nir_def *base = nir_fmul_imm(b, nir_fadd_imm(b, sum, 0.055f), 1.0f / 1.055f);
            sum = nir_bcsel(b, nir_flt_imm(b, sum, 0.04045f), nir_fmul_imm(b, sum, 1.0f / 12.92f),
                            nir_fpow(b, base, nir_imm_float(b, 2.4f)));
        }
        channels[i] = sum;
    }
    channels[3] = nir_imm_float(b, 1);
    return nir_vec(b, channels, 4);
}

static inline void
gfx_convert_video_texture(nir_builder *b, nir_tex_instr *tex, unsigned video)
{
    if (nir_tex_instr_is_query(tex) || nir_alu_type_get_base_type(tex->dest_type) != nir_type_float)
        return;
    nir_def *color;
    if (tex->op == nir_texop_tg4) {
        // One RGB component of four texels needs all three components of each.
        b->cursor = nir_before_instr(&tex->instr);
        nir_def *plane[3], *texel[4];
        for (unsigned c = 0; c < 3; ++c) {
            nir_tex_instr *gather = nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));
            gather->component = c;
            nir_builder_instr_insert(b, &gather->instr);
            plane[c] = nir_f2f32(b, &gather->def);
        }
        for (unsigned t = 0; t < 4; ++t)
            texel[t] = nir_channel(b, gfx_convert_video(b, nir_channel(b, plane[0], t), nir_channel(b, plane[1], t),
                                                        nir_channel(b, plane[2], t), video), tex->component);
        color = nir_f2fN(b, nir_vec(b, texel, 4), tex->def.bit_size);
        nir_def_replace(&tex->def, color);
        return;
    }
    b->cursor = nir_after_instr(&tex->instr);
    nir_def *sample = nir_f2f32(b, &tex->def);
    color = gfx_convert_video(b, nir_channel(b, sample, 0), nir_channel(b, sample, 1), nir_channel(b, sample, 2), video);
    color = nir_f2fN(b, nir_trim_vector(b, color, tex->def.num_components), tex->def.bit_size);
    nir_def_rewrite_uses_after(&tex->def, color);
}
