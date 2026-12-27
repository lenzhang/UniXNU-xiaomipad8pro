/* SPDX-License-Identifier: MIT */
/* A word read through a pointer to a vector of three halves (yzddmr6/onepluspad-2pro-macos b41d53e2), and the half
 * after it, through the passes Direct runs on what spirv_to_nir gives it. A control: the pinned Mesa, built as Direct
 * builds it, passes. Only a nir_deref.c with its assertions on stops here, at nir_bitcast_vector (README.md). */
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

#include <stdio.h>

static const nir_shader_compiler_options options;

static nir_def *
read_as(nir_builder *b, nir_deref_instr *from, const struct glsl_type *type)
{
   return nir_load_deref(b, nir_build_deref_cast(b, &from->def, nir_var_function_temp, type, 0));
}

static nir_def *
halves(nir_builder *b, unsigned x, unsigned y, unsigned z)
{
   return nir_vec3(b, nir_imm_intN_t(b, x, 16), nir_imm_intN_t(b, y, 16), nir_imm_intN_t(b, z, 16));
}

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "half3");
   nir_deref_instr *three = nir_build_deref_var(&b, nir_local_variable_create(b.impl, glsl_vector_type(GLSL_TYPE_UINT16, 3), "three"));
   nir_deref_instr *next = nir_build_deref_var(&b, nir_local_variable_create(b.impl, glsl_vector_type(GLSL_TYPE_UINT16, 3), "next"));
   nir_store_deref(&b, three, halves(&b, 0x1111, 0x2222, 0x3333), 7);
   nir_store_deref(&b, next, halves(&b, 0x4444, 0x5555, 0x6666), 7);
   nir_def *got[] = {
      read_as(&b, three, glsl_uint_type()),
      read_as(&b, next, glsl_uint_type()),
      nir_u2u32(&b, nir_channel(&b, nir_load_deref(&b, three), 2)),
      nir_u2u32(&b, nir_channel(&b, nir_load_deref(&b, next), 2)),
   };
   const uint32_t want[] = {0x22221111, 0x55554444, 0x3333, 0x6666};
   for (unsigned i = 0; i < ARRAY_SIZE(want); ++i)
      nir_store_ssbo(&b, got[i], nir_imm_int(&b, 0), nir_imm_int(&b, i * 4));
   nir_opt_deref(b.shader);
   nir_opt_dce(b.shader);
   nir_lower_vars_to_ssa(b.shader);
   for (bool progress = true; progress;) {
      progress = nir_opt_copy_prop(b.shader);
      progress |= nir_opt_constant_folding(b.shader);
   }
   unsigned bad = 0, seen = 0;
   nir_foreach_block(block, b.impl)
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_store_ssbo)
            continue;
         const nir_src value = nir_instr_as_intrinsic(instr)->src[0];
         const bool ok = nir_src_is_const(value) && nir_src_as_uint(value) == want[seen];
         printf("%u: %s\n", seen++, ok ? "ok" : "WRONG");
         bad += !ok;
      }
   if (bad)
      nir_print_shader(b.shader, stderr);
   return bad || seen != ARRAY_SIZE(want);
}
