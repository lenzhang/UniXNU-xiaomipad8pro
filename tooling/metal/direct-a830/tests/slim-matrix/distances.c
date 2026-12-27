// SPDX-License-Identifier: MIT
/* A shuffle at a constant distance is one exchange: lane ^ d, whether NIR sees the exclusive or
 * alone, under the guard of a block that not every lane executes, or on top of fixed bits. */
#include "tile_shuffle.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%d: %s\n", __LINE__, #test); abort(); } } while (0)

static uint64_t live;

/* The value of def in one lane. The shuffled value is the lane's own number, and the guard, a
 * load the lowering leaves alone, is the lane's bit of live. */
static unsigned
evaluate(nir_def *def, unsigned lane, nir_def *value)
{
   if (def == value)
      return lane;
   if (nir_def_is_const(def))
      return nir_scalar_as_uint(nir_get_scalar(def, 0));
   if (nir_def_is_intrinsic(def)) {
      nir_intrinsic_instr *intr = nir_def_as_intrinsic(def);
      if (intr->intrinsic == nir_intrinsic_load_subgroup_invocation)
         return lane;
      if (intr->intrinsic == nir_intrinsic_load_local_invocation_index)
         return (live >> lane) & 1;
      CHECK(intr->intrinsic == nir_intrinsic_shuffle_xor && intr->src[0].ssa == value);
      return lane ^ nir_src_as_uint(intr->src[1]);
   }
   nir_alu_instr *alu = nir_def_as_alu(def);
   unsigned a = evaluate(alu->src[0].src.ssa, lane, value);
   if (alu->op == nir_op_bcsel)
      return evaluate(alu->src[a ? 1 : 2].src.ssa, lane, value);
   unsigned b = evaluate(alu->src[1].src.ssa, lane, value);
   if (alu->op == nir_op_iand)
      return a & b;
   CHECK(alu->op == nir_op_ieq);
   return a == b;
}

int
main(void)
{
   const nir_shader_compiler_options options = {0};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "distances");
   nir_def *lane = nir_load_subgroup_invocation(&b);
   nir_def *value = nir_load_local_invocation_index(&b), *on = nir_load_local_invocation_index(&b);
   struct tile_exchanges cache = {0};
   unsigned checks = 0, exchanges = 0;
   /* mask fixes lane bits before the distance is applied; 0 is a tile multiply's read. */
   static const unsigned masks[] = {0, 1, 9, 22};
   for (unsigned m = 0; m < ARRAY_SIZE(masks); ++m) {
      for (unsigned d = 1; d < 64; ++d) {
         for (unsigned guard = 0; guard < 3; ++guard) {
            nir_def *kept = masks[m] ? nir_iand_imm(&b, lane, ~masks[m]) : lane;
            nir_def *index = nir_ixor(&b, kept, nir_imm_int(&b, d));
            if (guard)
               index = guard == 1 ? nir_bcsel(&b, on, index, lane) : nir_bcsel(&b, on, lane, index);
            nir_def *read = nir_shuffle(&b, value, index);
            nir_def *use = nir_iadd_imm(&b, read, 1);
            /* Past 31 the lane is in another Metal simdgroup: left to the general shuffle. */
            CHECK(lower_tile_shuffle(&b, nir_def_as_intrinsic(read), &cache) == (d < 32));
            b.cursor = nir_after_instr(nir_def_instr(use));
            if (d >= 32)
               continue;
            nir_def *result = nir_def_as_alu(use)->src[0].src.ssa;
            static const uint64_t lanes[] = {~0ull, 0, 0x5555555555555555ull, 0xdeadbeefcafebabeull};
            for (unsigned p = 0; p < ARRAY_SIZE(lanes); ++p) {
               live = lanes[p];
               for (unsigned i = 0; i < 64; ++i, ++checks) {
                  const bool reads = !guard || ((live >> i) & 1) == (guard == 1);
                  CHECK(evaluate(result, i, value) == (reads ? (i & ~masks[m]) ^ d : i));
               }
            }
         }
      }
      if (m)
         continue;
      nir_foreach_block(block, b.impl)
         nir_foreach_instr(instr, block)
            exchanges += instr->type == nir_instr_type_intrinsic &&
                         nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_shuffle_xor;
      CHECK(exchanges == 31); /* one for each distance, shared by the guarded reads */
   }
   printf("%u lanes compared, %u exchanges for 31 distances\n", checks, exchanges);
   ralloc_free(b.shader);
   return 0;
}
