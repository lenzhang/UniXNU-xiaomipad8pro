/* SPDX-License-Identifier: MIT */
#pragma once

#include "tile_predicates.h"

/* A predicated increment is the only way the counter can change.
 * The successful bound is checked on the current value, not on an
 * expression that might already have wrapped. */
static bool
narrow_tile_index(nir_builder *b, nir_phi_instr *phi, void *unused)
{
   nir_def *idx = &phi->def, *init, *step;
   if (idx->num_components != 1 || idx->bit_size != 64)
      return false;
   nir_loop *loop = tile_recurrence(idx, &init, &step);
   nir_def *zext = loop ? tile_operand(init, nir_op_u2u64, 0) : NULL;
   if (!loop || !((zext && zext->bit_size <= 32) ||
                  (nir_def_is_const(init) && nir_scalar_as_uint(nir_get_scalar(init, 0)) <= UINT32_MAX)))
      return false;

   nir_def *guard;
   unsigned delta;
   if (tile_operand(step, nir_op_iadd, 0) == idx) {
      guard = tile_operand(tile_operand(step, nir_op_iadd, 1), nir_op_b2i64, 0);
      delta = 1;
   } else {
      if (nir_def_instr_type(step) != nir_instr_type_phi)
         return false;
      nir_block *merge = nir_def_block(step);
      nir_cf_node *prev = nir_cf_node_prev(&merge->cf_node);
      if (!prev || prev->type != nir_cf_node_if || nir_block_num_preds(merge) != 2)
         return false;
      nir_if *branch = nir_cf_node_as_if(prev);
      guard = branch->condition.ssa;
      nir_def *add = NULL;
      nir_foreach_phi_src(src, nir_def_as_phi(step)) {
         if (src->pred == nir_if_last_then_block(branch))
            add = src->src.ssa;
         else if (src->pred != nir_if_last_else_block(branch) || src->src.ssa != idx)
            return false;
      }
      if (tile_operand(add, nir_op_iadd, 0) != idx)
         return false;
      nir_def *bits = tile_operand(tile_operand(add, nir_op_iadd, 1), nir_op_u2u64, 0);
      if (!tile_operand(bits, nir_op_bit_count, 0))
         return false;
      delta = 64;
   }

   nir_def *test = tile_operand(guard, nir_op_iand, 1);
   nir_def *bound = tile_operand(test, nir_op_ult, 1);
   if (!bound || !nir_def_is_const(bound) || tile_operand(test, nir_op_ult, 0) != idx ||
       nir_scalar_as_uint(nir_get_scalar(bound, 0)) > UINT32_MAX - delta + 1u)
      return false;

   nir_block *pre = nir_loop_predecessor_block(loop);
   nir_block *latch = nir_loop_last_block(loop);
   nir_phi_instr *small = nir_phi_instr_create(b->shader);
   nir_def_init(&small->instr, &small->def, 1, 32);
   b->cursor = nir_after_block_before_jump(pre);
   nir_phi_instr_add_src(small, pre, nir_u2u32(b, init));
   b->cursor = nir_after_block_before_jump(latch);
   nir_phi_instr_add_src(small, latch, nir_u2u32(b, step));
   nir_instr_insert_before(&phi->instr, &small->instr);
   b->cursor = nir_before_block_after_phis(nir_loop_first_block(loop));
   nir_def_replace(idx, nir_u2u64(b, &small->def));
   return true;
}
