/* SPDX-License-Identifier: MIT */
#include "tile_shuffle.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%d: %s\n", __LINE__, #test); abort(); } } while (0)

/* Interpret the actual lowering. Use the original lane number as a
 * provenance tag for all 32 payload bits, including signed zero and NaNs. */
static unsigned
evaluate(nir_def *def, unsigned lane, nir_def *source)
{
   if (def == source)
      return lane;
   if (nir_def_is_const(def))
      return nir_scalar_as_uint(nir_get_scalar(def, 0));
   if (nir_def_is_intrinsic(def)) {
      nir_intrinsic_instr *intr = nir_def_as_intrinsic(def);
      if (intr->intrinsic == nir_intrinsic_load_subgroup_invocation)
         return lane;
      CHECK(intr->intrinsic == nir_intrinsic_shuffle_xor);
      CHECK(intr->src[0].ssa == source && nir_src_is_const(intr->src[1]));
      return lane ^ nir_src_as_uint(intr->src[1]);
   }
   nir_alu_instr *alu = nir_def_as_alu(def);
   unsigned a = evaluate(alu->src[0].src.ssa, lane, source);
   if (alu->op == nir_op_bcsel)
      return evaluate(alu->src[a ? 1 : 2].src.ssa, lane, source);
   unsigned b = evaluate(alu->src[1].src.ssa, lane, source);
   if (alu->op == nir_op_iand)
      return a & b;
   CHECK(alu->op == nir_op_ieq);
   return a == b;
}

int
main(void)
{
   const nir_shader_compiler_options options = {0};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "tile");
   nir_def *lane = nir_load_subgroup_invocation(&b);
   nir_def *value = nir_load_local_invocation_index(&b);
   struct tile_exchanges cache = {0};
   unsigned checks = 0;
   for (unsigned mask = 1; mask < 64; ++mask) {
      for (unsigned fixed = 0; fixed <= mask; ++fixed) {
         if (fixed & ~mask)
            continue;
         nir_def *index = nir_ior_imm(&b, nir_iand_imm(&b, lane, ~mask), fixed);
         nir_def *read = nir_shuffle(&b, value, index);
         nir_def *use = nir_iadd_imm(&b, read, 1);
         const bool lowered = lower_tile_shuffle(&b, nir_def_as_intrinsic(read), &cache);
         CHECK(lowered == (mask < 32 && __builtin_popcount(mask) <= 3));
         b.cursor = nir_after_instr(nir_def_instr(use));
         nir_def *result = nir_def_as_alu(use)->src[0].src.ssa;
         if (!lowered) {
            CHECK(result == read);
            continue;
         }
         for (unsigned i = 0; i < 64; ++i) {
            CHECK(evaluate(result, i, value) == ((i & ~mask) | fixed));
            ++checks;
         }
      }
   }
   nir_def *dynamic = nir_shuffle(&b, value, nir_ixor(&b, value, lane));
   CHECK(!lower_tile_shuffle(&b, nir_def_as_intrinsic(dynamic), &cache));
   unsigned exchanges = 0;
   nir_foreach_block(block, b.impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_intrinsic &&
             nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_shuffle_xor)
            ++exchanges;
      }
   }
   CHECK(exchanges == 25); /* C(5,1) + C(5,2) + C(5,3), shared across all reads */
   printf("%u exact lane comparisons, %u distinct exchanges\n", checks, exchanges);
   ralloc_free(b.shader);
   return 0;
}
