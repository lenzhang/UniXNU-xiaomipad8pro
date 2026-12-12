/* SPDX-License-Identifier: MIT */
#pragma once

#include "tile_loops.h"
#include "air_reads.h"

static bool
vote_word(nir_intrinsic_instr *intr, uint32_t *offset)
{
   unsigned index = intr->intrinsic == nir_intrinsic_store_shared;
   uint32_t relative;
   if (!tile_literal(intr->src[index].ssa, &relative) ||
       relative > UINT32_MAX - nir_intrinsic_base(intr))
      return false;
   *offset = relative + nir_intrinsic_base(intr);
   return (*offset & 3) == 0;
}

struct tile_vote {
   nir_instr *first, *op, *middle;
   nir_intrinsic_instr *load;
   nir_def *predicate;
};

static bool
match_tile_vote(nir_instr *instr, unsigned bytes, struct tile_vote *vote)
{
   if (instr->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *clear = nir_instr_as_intrinsic(instr);
   uint32_t word, other;
   if (clear->intrinsic != nir_intrinsic_store_shared ||
       nir_intrinsic_access(clear) != ACCESS_ATOMIC ||
       nir_intrinsic_write_mask(clear) != 1 ||
       !air_literal(clear->src[0].ssa, 0) ||
       !vote_word(clear, &word) || word > bytes - 4)
      return false;
   nir_instr *first = nir_instr_next(instr);
   if (!tile_barrier(first))
      return false;
   nir_instr *cast = nir_instr_next(first);
   if (!cast || cast->type != nir_instr_type_alu)
      return false;
   nir_def *v = &nir_instr_as_alu(cast)->def;
   nir_def *predicate = tile_operand(v, nir_op_b2i32, 0);
   nir_instr *op = nir_instr_next(cast);
   if (!predicate || v->num_components != 1 || !op || op->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *atomic = nir_instr_as_intrinsic(op);
   if (atomic->intrinsic != nir_intrinsic_shared_atomic ||
       nir_intrinsic_atomic_op(atomic) != nir_atomic_op_ior || atomic->src[1].ssa != v ||
       !nir_def_is_unused(&atomic->def) || !vote_word(atomic, &other) || other != word)
      return false;
   nir_instr *middle = nir_instr_next(op);
   if (!tile_barrier(middle))
      return false;
   nir_instr *read = nir_instr_next(middle);
   if (!read || read->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *load = nir_instr_as_intrinsic(read);
   if (load->intrinsic != nir_intrinsic_load_shared || load->def.bit_size != 32 ||
       load->def.num_components != 1 || nir_intrinsic_access(load) != ACCESS_ATOMIC ||
       !vote_word(load, &other) || other != word || !tile_barrier(nir_instr_next(read)))
      return false;

   *vote = (struct tile_vote){first, op, middle, load, predicate};
   return true;
}

/* After explicit IO lowering these are all possible Direct shared
 * accesses. If every one belongs to a vote, no other code can observe
 * the initial clear or the final word. */
static bool
only_tile_votes(nir_function_impl *impl, unsigned bytes)
{
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic ||
             !nir_is_shared_access(nir_instr_as_intrinsic(instr)))
            continue;
         struct tile_vote vote;
         if (!match_tile_vote(instr, bytes, &vote))
            return false;
         instr = &vote.load->instr;
      }
   }
   return true;
}

/* A layout change must not remap existing cross-lane operations. */
static bool
tile_uses_subgroups(nir_function_impl *impl)
{
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (nir_intrinsic_has_semantic(intr, NIR_INTRINSIC_SUBGROUP) ||
             intr->intrinsic == nir_intrinsic_load_subgroup_id ||
             intr->intrinsic == nir_intrinsic_load_subgroup_invocation)
            return true;
      }
   }
   return false;
}

/* Workgroup loop continuation is sometimes a shared boolean reduction:
 * atomicStore(0), join, atomicOr(bool), join, atomicLoad(), join.
 * Keep the first and last joins. Unless the whole shared region is
 * vote scratch, also keep the initial clear and publish the final word.
 * Nobody observes an intermediate OR value. No other effect can occur
 * between the joins, and an invocation skipping a workgroup rendezvous
 * would already violate the execution scope of the original barriers. */
static bool
lower_tile_votes(nir_shader *nir, unsigned wave, unsigned limit, bool linear)
{
   const uint16_t *local = nir->info.workgroup_size;
   uint64_t size = (uint64_t)local[0] * local[1] * local[2];
   unsigned bytes = nir->info.shared_size;
   if (nir->info.workgroup_size_variable || !size || size > 1024 ||
       !util_is_power_of_two_nonzero(wave) ||
       bytes < 4 || bytes > limit || nir->info.derivative_group != DERIVATIVE_GROUP_NONE)
      return false;

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   /* One vector read per reduction. More waves need additional
    * live values in precisely the groups most sensitive to spills. */
   if (size > 4 * wave)
      return false;
   bool isolated = only_tile_votes(impl, bytes);
   unsigned waves = DIV_ROUND_UP(size, wave);
   unsigned temp = isolated ? 0 : ALIGN_POT(bytes, 4);
   if (waves > 1) {
      if (size % wave || (!linear && tile_uses_subgroups(impl)))
         return false;
      if (isolated) {
         if (waves * 4 > bytes)
            return false;
      } else if (waves != 2 || temp + 8 > limit || temp + 8 > ALIGN_POT(bytes, 1024)) {
         /* Keep the original shared allocation in 1 KiB units. */
         return false;
      }
   }

   nir_builder b = nir_builder_create(impl);
   bool progress = false;
   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         struct tile_vote vote;
         if (!match_tile_vote(instr, bytes, &vote))
            continue;
         b.cursor = nir_before_instr(vote.first);
         nir_def *result = nir_b2i32(&b, nir_vote_any(&b, 1, vote.predicate));
         if (waves > 1) {
            nir_def *id = nir_load_local_invocation_id(&b);
            nir_def *x = nir_channel(&b, id, 0);
            if (local[1] > 1)
               x = nir_iadd(&b, x, nir_imul_imm(&b, nir_channel(&b, id, 1), local[0]));
            if (local[2] > 1)
               x = nir_iadd(&b, x, nir_imul_imm(&b, nir_channel(&b, id, 2), local[0] * local[1]));
            nir_def *offset = nir_ishl_imm(&b, nir_ushr_imm(&b, x, util_logbase2(wave)), 2);
            /* ir3 emits BASE directly as a signed 13-bit STL displacement.
             * Keep the full byte address in SSA, as for the LDL below.
             * nir_opt_offsets can fold it back only when it fits. */
            nir_store_shared(&b, result, nir_iadd_imm(&b, offset, temp),
                             .align_mul = 4, .access = ACCESS_ATOMIC);
            b.cursor = nir_after_instr(vote.first);
            /* The caller pins linear order and single waves. Each
             * wave writes one identical atomic value at flat ID / wave.
             * The retained joins publish it and guard slot reuse. */
            nir_def *values = nir_load_shared(&b, waves, 32, nir_imm_int(&b, temp), .align_mul = 4);
            result = nir_channel(&b, values, 0);
            for (unsigned k = 1; k < waves; ++k)
               result = nir_ior(&b, result, nir_channel(&b, values, k));
            if (!isolated)
               nir->info.shared_size = temp + 8;
         }
         if (isolated) {
            nir_instr_remove(instr);
         } else {
            nir_intrinsic_instr *clear = nir_instr_as_intrinsic(instr);
            if (waves == 1)
               b.cursor = nir_after_instr(vote.first);
            nir_store_shared(&b, result, clear->src[1].ssa, .base = nir_intrinsic_base(clear),
                             .align_mul = 4, .access = ACCESS_ATOMIC);
         }
         nir_def_replace(&vote.load->def, result);
         nir_instr_remove(vote.middle);
         nir_instr_remove(vote.op);
         progress = true;
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* Lowering a vote followed by a loop exit can leave two workgroup
 * joins separated only by the exit test. Walk back on the unique
 * incoming edge, never through a merge or backedge. Every invocation
 * reaching this second join has already rendezvoused at the first.
 * No memory, subgroup operation or other effect may intervene. */
static bool
already_joined(nir_instr *join)
{
   nir_block *block = join->block;
   nir_instr *instr = nir_instr_prev(join);
   for (unsigned depth = 0; depth < 4; ++depth) {
      for (; instr; instr = nir_instr_prev(instr)) {
         if (instr->type == nir_instr_type_load_const || instr->type == nir_instr_type_alu ||
             instr->type == nir_instr_type_phi)
            continue;
         if (instr->type == nir_instr_type_jump && nir_instr_as_jump(instr)->type == nir_jump_break)
            continue;
         return tile_barrier(instr);
      }
      if (nir_block_num_preds(block) != 1)
         return false;
      nir_foreach_pred(pred, block) {
         if (pred->index >= block->index)
            return false;
         block = pred;
         break;
      }
      instr = exec_list_is_empty(&block->instr_list) ? NULL : nir_block_last_instr(block);
   }
   return false;
}

static bool
merge_tile_joins(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_metadata_require(impl, nir_metadata_block_index);
   bool progress = false;
   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (tile_barrier(instr) && already_joined(instr)) {
            nir_instr_remove(instr);
            progress = true;
         }
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* A workgroup OR of an initially empty active mask cannot reach its
 * backedge when a zero result breaks immediately. This is a first-trip
 * proof, independent of the latch expression. Keep the visible clear
 * and the joins, including their ordering of unrelated shared accesses. */
static bool
fold_empty_tile_votes(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   if (!impl->structured || nir->info.shared_size < 4)
      return false;

   bool progress = false;
   nir_foreach_block(block, impl) {
      nir_if *exit = nir_block_get_following_if(block);
      if (!exit || !nir_block_ends_in_break(nir_if_first_then_block(exit)))
         continue;
      nir_def *cmp = exit->condition.ssa;
      nir_def *word = tile_operand(cmp, nir_op_ieq, 0);
      if (!word || !air_literal(tile_operand(cmp, nir_op_ieq, 1), 0))
         continue;
      nir_foreach_instr(instr, block) {
         struct tile_vote vote;
         if (!match_tile_vote(instr, nir->info.shared_size, &vote) ||
             word != &vote.load->def)
            continue;
         nir_def *init, *step;
         nir_loop *loop = tile_recurrence(vote.predicate, &init, &step);
         if (!loop || nir_loop_first_block(loop) != block ||
             !nir_def_is_const(init) || nir_scalar_as_bool(nir_get_scalar(init, 0)))
            continue;
         nir_def_replace(word, nir_instr_as_intrinsic(instr)->src[0].ssa);
         nir_instr_remove(vote.op);
         progress = true;
         break;
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}
