/* SPDX-License-Identifier: MIT */
#pragma once

#include "tile_predicates.h"
#include "tile_votes.h"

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

/* The enclosing workgroup just voted to continue with exactly this
 * mask. A child in its body therefore starts with at least one lane.
 * Never infer non-emptiness from a per-invocation condition. */
static bool
parent_voted(nir_loop *loop, nir_def *mask, unsigned bytes)
{
   nir_cf_node *parent = loop->cf_node.parent;
   if (parent->type != nir_cf_node_loop)
      return false;
   nir_block *header = nir_loop_first_block(nir_cf_node_as_loop(parent));
   nir_foreach_instr(instr, header) {
      struct tile_vote vote;
      nir_def *initial, *step;
      if (match_tile_vote(instr, bytes, &vote) && vote.predicate == mask &&
          tile_vote_loop(header, &vote, &initial, &step))
         return true;
   }
   return false;
}

/* The final value may replace the clear only if nobody can still
 * observe the word from an earlier phase. Check the entry and latch
 * independently. Each must follow a common workgroup join on all
 * incoming paths with only local computation since that join. */
static nir_instr *
prior_tile_join(nir_block *block, unsigned *budget)
{
   if (!*budget)
      return NULL;
   --*budget;
   nir_foreach_instr_reverse(instr, block) {
      if (tile_barrier(instr))
         return instr;
      if (instr->type == nir_instr_type_load_const || instr->type == nir_instr_type_phi ||
          instr->type == nir_instr_type_alu || instr->type == nir_instr_type_deref)
         continue;
      if (instr->type == nir_instr_type_jump && nir_instr_as_jump(instr)->type == nir_jump_break)
         continue;
      if (instr->type == nir_instr_type_intrinsic) {
         nir_intrinsic_instr *io = nir_instr_as_intrinsic(instr);
         if (io->intrinsic == nir_intrinsic_store_deref &&
             nir_deref_mode_is(nir_src_as_deref(io->src[0]), nir_var_function_temp))
            continue;
      }
      return NULL;
   }

   nir_instr *join = NULL;
   nir_foreach_pred(pred, block) {
      if (pred->index >= block->index)
         return NULL;
      nir_instr *other = prior_tile_join(pred, budget);
      if (!other || (join && other != join))
         return NULL;
      join = other;
   }
   return join;
}

static bool
can_publish_count(nir_loop *loop, nir_instr *clear)
{
   for (nir_instr *i = nir_instr_prev(clear); i; i = nir_instr_prev(i)) {
      if (i->type != nir_instr_type_load_const && i->type != nir_instr_type_phi &&
          i->type != nir_instr_type_alu)
         return false;
   }
   unsigned budget = 16;
   return prior_tile_join(nir_loop_predecessor_block(loop), &budget) &&
          prior_tile_join(nir_loop_last_block(loop), &budget);
}

/* All initially live lanes count from zero to the same positive
 * limit. Others remain inactive. At header k the workgroup OR is
 * therefore k != limit, even on the final trip. Publish the final
 * bit directly between the proven prior join and the retained join.
 * No subgroup layout or cross-wave temporary is needed for this vote. */
static bool
count_tile_votes(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   if (!impl->structured || nir->info.shared_size < 4)
      return false;
   nir_metadata_require(impl, nir_metadata_block_index);
   nir_builder b = nir_builder_create(impl);
   bool progress = false;
   nir_foreach_block_reverse(block, impl) {
      nir_foreach_instr(instr, block) {
         struct tile_vote vote;
         if (!match_tile_vote(instr, nir->info.shared_size, &vote))
            continue;
         nir_def *live = vote.predicate, *initial, *step;
         nir_loop *loop = tile_vote_loop(block, &vote, &initial, &step);
         if (!loop || tile_operand(step, nir_op_iand, 0) != live ||
             nir_block_num_preds(nir_loop_successor_block(loop)) != 1 ||
             !parent_voted(loop, initial, nir->info.shared_size) || !can_publish_count(loop, instr))
            continue;
         nir_def *keep = tile_operand(step, nir_op_iand, 1);
         nir_def *next = tile_operand(keep, nir_op_ine, 0);
         uint32_t limit, mask;
         if (!next || !tile_literal(tile_operand(keep, nir_op_ine, 1), &limit) || !limit)
            continue;
         nir_def *add = next;
         if (tile_operand(next, nir_op_iand, 0)) {
            if (!tile_literal(tile_operand(next, nir_op_iand, 1), &mask) ||
                (mask & (mask + 1)) || limit > mask)
               continue;
            add = tile_operand(next, nir_op_iand, 0);
         }
         nir_def *i = tile_operand(add, nir_op_iadd, 0), *zero, *update;
         if (!air_literal(tile_operand(add, nir_op_iadd, 1), 1) ||
             tile_recurrence(i, &zero, &update) != loop || !air_literal(zero, 0))
            continue;
         if (!(tile_operand(update, nir_op_bcsel, 0) == live &&
               tile_operand(update, nir_op_bcsel, 1) == next &&
               tile_operand(update, nir_op_bcsel, 2) == i) &&
             !(add == next && tile_operand(update, nir_op_iadd, 0) == i &&
               tile_operand(tile_operand(update, nir_op_iadd, 1), nir_op_b2i32, 0) == live))
            continue;

         nir_phi_instr *trip = nir_phi_instr_create(nir);
         nir_def_init(&trip->instr, &trip->def, 1, 32);
         nir_phi_instr_add_src(trip, nir_loop_predecessor_block(loop), zero);
         nir_block *latch = nir_loop_last_block(loop);
         b.cursor = nir_after_block_before_jump(latch);
         nir_phi_instr_add_src(trip, latch, nir_iadd_imm(&b, &trip->def, 1));
         nir_instr_insert_before_block(block, &trip->instr);
         b.cursor = nir_before_block_after_phis(block);
         nir_def *run = nir_ine_imm(&b, &trip->def, limit);
         nir_def_replace(live, nir_iand(&b, initial, run));
         nir_def_replace(i, nir_bcsel(&b, initial, &trip->def, zero));
         b.cursor = nir_before_instr(instr);
         nir_def *result = nir_b2i32(&b, run);
         nir_intrinsic_instr *clear = nir_instr_as_intrinsic(instr);
         nir_src_rewrite(&clear->src[0], result);
         nir_instr_remove(vote.first);
         nir_def_replace(&vote.load->def, result);
         nir_instr_remove(vote.op);
         nir_instr_remove(vote.middle);
         loop->control = nir_loop_control_dont_unroll;
         progress = true;
         break;
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}
