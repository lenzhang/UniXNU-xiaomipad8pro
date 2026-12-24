/* SPDX-License-Identifier: MIT */
/* The translator marks the read-only device-address places of a module NonWritable
 * (air/0069, 0070). Only the reordered build of a graphics stage may act on the mark; it ships
 * only where it pays. Every other build drops the mark and gives the code it gave without it. */
#pragma once

#include "nir_builder.h"

static inline bool
direct_global_drop_read_only(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
    (void)b;
    (void)data;
    if (intr->intrinsic != nir_intrinsic_load_deref ||
        !nir_deref_mode_is(nir_src_as_deref(intr->src[0]), nir_var_mem_global))
        return false;
    const enum gl_access_qualifier access = nir_intrinsic_access(intr);
    if (!(access & ACCESS_NON_WRITEABLE))
        return false;
    nir_intrinsic_set_access(intr, access & ~ACCESS_NON_WRITEABLE);
    return true;
}

/* Run before explicit IO. */
static inline bool
direct_global_ignore_read_only(nir_shader *nir)
{
    return nir_shader_intrinsics_pass(nir, direct_global_drop_read_only, nir_metadata_all, NULL);
}
