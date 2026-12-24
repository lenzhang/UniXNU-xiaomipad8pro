/* SPDX-License-Identifier: MIT */
#pragma once

#include "nir_builder.h"

// A8XX's ASTC decoder produces a floating intermediate for both LDR and HDR. LDR/sRGB views are
// marked in the view-class lookup; clamp only those floating sample results, never HDR or queries.
static inline void
gfx_clamp_unorm_texture(nir_builder *b, nir_tex_instr *tex, nir_def *marked)
{
    if (nir_tex_instr_is_query(tex) || nir_alu_type_get_base_type(tex->dest_type) != nir_type_float)
        return;
    b->cursor = nir_after_instr(&tex->instr);
    nir_def *clamped = nir_fsat(b, &tex->def);
    nir_def *result = nir_bcsel(b, marked, clamped, &tex->def);
    nir_def_rewrite_uses_after(&tex->def, result);
}
