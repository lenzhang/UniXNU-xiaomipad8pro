/* SPDX-License-Identifier: MIT */
#pragma once

#include "nir_builder.h"
#include "util/hash_table.h"

/* Metal tile multiplies read a row or column at (lane & keep) | fixed.
 * ir3 otherwise serializes a varying shuffle in a loop over all distinct
 * relative indices. Recognize lane-wise bit operations after NIR folding.
 * Evaluating at zero and all ones gives the two possible outputs per bit.
 * A tile multiply reads at lane ^ distance: one exchange per value.
 *
 * A block the translator cannot prove whole-subgroup guards each read as
 * bcsel(on, idx, lane): on is idx's ballot bit, a clear bit reads the invoking
 * lane's own value, and an undefined leaf value is discarded by the bcsel. */
static bool
is_lane(nir_def *def)
{
   return nir_def_is_intrinsic(def) &&
          nir_def_as_intrinsic(def)->intrinsic == nir_intrinsic_load_subgroup_invocation;
}

static bool
lane_bits(nir_def *def, unsigned depth, uint32_t *zero, uint32_t *ones)
{
   if (!depth || def->num_components != 1 || def->bit_size != 32)
      return false;
   if (is_lane(def)) {
      *zero = 0;
      *ones = UINT32_MAX;
      return true;
   }
   if (nir_def_is_const(def)) {
      *zero = *ones = nir_scalar_as_uint(nir_get_scalar(def, 0));
      return true;
   }
   if (!nir_def_is_alu(def))
      return false;
   nir_alu_instr *alu = nir_def_as_alu(def);
   if (alu->op != nir_op_iand && alu->op != nir_op_ior && alu->op != nir_op_ixor)
      return false;
   uint32_t a, b, c, d;
   if (!lane_bits(alu->src[0].src.ssa, depth - 1, &a, &b) ||
       !lane_bits(alu->src[1].src.ssa, depth - 1, &c, &d))
      return false;
   *zero = alu->op == nir_op_iand ? a & c : alu->op == nir_op_ior ? a | c : a ^ c;
   *ones = alu->op == nir_op_iand ? b & d : alu->op == nir_op_ior ? b | d : b ^ d;
   return true;
}

/* Share the exchange across cells in one straight-line tile. A different
 * block can have a different set of participating invocations. */
struct lane_exchange {
   nir_block *block;
   nir_def *source;
   nir_def *values[32];
};

struct tile_exchanges {
   struct lane_exchange slots[8];
   unsigned next;
};

/* Every candidate reads directly from the original value. Passing data
 * through intermediate lanes would be invalid under divergent control flow. */
static nir_def *
select_lane(nir_builder *b, struct lane_exchange *ex, nir_def *lane,
            uint32_t bits, uint32_t fixed, uint32_t delta)
{
   if (!bits) {
      if (!ex->values[delta])
         ex->values[delta] = nir_shuffle_xor(b, ex->source, nir_imm_int(b, delta));
      return ex->values[delta];
   }

   const uint32_t bit = bits & -bits;
   nir_def *same = select_lane(b, ex, lane, bits ^ bit, fixed, delta);
   nir_def *other = select_lane(b, ex, lane, bits ^ bit, fixed, delta | bit);
   return nir_bcsel(b, nir_ieq_imm(b, nir_iand_imm(b, lane, bit), fixed & bit), same, other);
}

static bool
lower_tile_shuffle(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_shuffle || intr->def.bit_size != 32 ||
       intr->def.num_components != 1)
      return false;
   /* The guard names the invoking lane in the arm the index is not in. */
   nir_def *guard = NULL, *index = intr->src[1].ssa;
   bool index_first = false;
   if (nir_def_is_alu(index)) {
      nir_alu_instr *sel = nir_def_as_alu(index);
      /* A scalar condition only: the guard is reused as the new bcsel's. */
      if (sel->op == nir_op_bcsel && sel->src[0].src.ssa->num_components == 1 &&
          !sel->src[0].swizzle[0] &&
          !sel->src[1].swizzle[0] && !sel->src[2].swizzle[0]) {
         index_first = is_lane(sel->src[2].src.ssa);
         if (index_first || is_lane(sel->src[1].src.ssa)) {
            guard = sel->src[0].src.ssa;
            index = sel->src[index_first ? 1 : 2].src.ssa;
         }
      }
   }
   uint32_t zero, ones;
   if (!lane_bits(index, 5, &zero, &ones))
      return false;
   /* An inverted bit is one at zero and zero at all ones: every lane reads
    * at that distance. A constant bit is the same at both. Fix at most three
    * bits, and stay inside one Metal SIMD group, bounding expansion to eight
    * XOR reads. */
   const uint32_t flip = zero & ~ones, bits = ~(zero ^ ones);
   if (!(bits | flip) || ((bits | flip) & ~31u) || __builtin_popcount(bits) > 3)
      return false;

   struct tile_exchanges *cache = data;
   nir_def *value = intr->src[0].ssa;
   struct lane_exchange *ex = NULL;
   for (unsigned i = 0; i < ARRAY_SIZE(cache->slots); ++i) {
      if (cache->slots[i].source == value && cache->slots[i].block == intr->instr.block) {
         ex = &cache->slots[i];
         break;
      }
   }
   if (!ex) {
      ex = &cache->slots[cache->next++ % ARRAY_SIZE(cache->slots)];
      *ex = (struct lane_exchange){ intr->instr.block, value, {value} };
   }
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *result = select_lane(b, ex, nir_load_subgroup_invocation(b),
                                 bits, zero, flip);
   if (guard)
      result = nir_bcsel(b, guard, index_first ? result : value,
                         index_first ? value : result);
   nir_def_replace(&intr->def, result);
   return true;
}

/* Exchanges of one value over one distance in one block have the same lanes taking part, so they bring the
 * same cells. NIR's own CSE leaves every subgroup operation alone. The products of an unrolled tile read
 * the rows and columns they have in common this way; each round lets the next one see equal sources. */
static bool
share_lane_moves(nir_shader *nir)
{
   bool progress = false;
   nir_foreach_function_impl(impl, nir) {
      bool shared = false;
      nir_foreach_block(block, impl) {
         struct hash_table_u64 *seen = NULL;
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *move = nir_instr_as_intrinsic(instr);
            if (move->intrinsic != nir_intrinsic_shuffle_xor || !nir_src_is_const(move->src[1]))
               continue;
            if (!seen)
               seen = _mesa_hash_table_u64_create(NULL);
            const uint64_t key = (uint64_t)move->src[0].ssa->index << 32 | nir_src_as_uint(move->src[1]);
            nir_def *first = _mesa_hash_table_u64_search(seen, key);
            if (first) {
               nir_def_replace(&move->def, first);
               shared = true;
            } else {
               _mesa_hash_table_u64_insert(seen, key, &move->def);
            }
         }
         _mesa_hash_table_u64_destroy(seen);
      }
      progress |= nir_progress(shared, impl, nir_metadata_control_flow);
   }
   return progress;
}
