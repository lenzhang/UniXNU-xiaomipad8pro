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
match_vote_sequence(nir_instr *instr, unsigned bytes, struct tile_vote *vote, bool constant)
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
   nir_def *predicate = NULL;
   nir_instr *op = cast;
   if (!constant) {
      if (!cast || cast->type != nir_instr_type_alu)
         return false;
      nir_def *v = &nir_instr_as_alu(cast)->def;
      predicate = tile_operand(v, nir_op_b2i32, 0);
      if (!predicate || v->num_components != 1)
         return false;
      op = nir_instr_next(cast);
   }
   if (!op || op->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *atomic = nir_instr_as_intrinsic(op);
   if (atomic->intrinsic != nir_intrinsic_shared_atomic ||
       nir_intrinsic_atomic_op(atomic) != nir_atomic_op_ior ||
       (constant ? !air_literal(atomic->src[1].ssa, 0) : atomic->src[1].ssa != nir_instr_def(cast)) ||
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

static bool
match_tile_vote(nir_instr *instr, unsigned bytes, struct tile_vote *vote)
{
   return match_vote_sequence(instr, bytes, vote, false);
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
lower_tile_votes(nir_shader *nir, unsigned wave, unsigned limit, bool linear, bool packed_records)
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
      } else if (packed_records && waves == 2 && bytes >= 12) {
         /* The record pass checked every suffix access. Both record
          * exchanges and votes finish with a workgroup join, and every
          * new exchange overwrites all records before reading them. */
         temp = bytes - 8;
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

/* A false initial predicate cannot reach its backedge if a zero
 * workgroup OR breaks immediately. Check the actual branch and the
 * header (a break from a nested loop would not suffice). */
static nir_loop *
tile_vote_loop(nir_block *block, struct tile_vote *vote, nir_def **initial, nir_def **step)
{
   nir_if *exit = nir_block_get_following_if(block);
   if (!exit || !nir_block_ends_in_break(nir_if_first_then_block(exit)))
      return NULL;
   nir_def *cmp = exit->condition.ssa;
   if (tile_operand(cmp, nir_op_ieq, 0) != &vote->load->def ||
       !air_literal(tile_operand(cmp, nir_op_ieq, 1), 0))
      return NULL;
   nir_loop *loop = tile_recurrence(vote->predicate, initial, step);
   return loop && nir_loop_first_block(loop) == block ? loop : NULL;
}

/* An isolated vote is the only user of shared storage. Each vote
 * publishes its clear at the first workgroup barrier and protects its
 * final load with a trailing barrier. On every incoming edge to a vote
 * loop, an additional shared-only barrier can therefore be subsumed by
 * the clear's barrier. No observable work may move across that join.
 * In particular, never cross a memory or subgroup operation, and keep
 * every global/SSBO barrier in the body. */
static bool
fold_vote_entry_joins(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   unsigned bytes = nir->info.shared_size;
   if (bytes < 4 || !impl->structured || !only_tile_votes(impl, bytes))
      return false;
   bool progress = false;
   nir_foreach_block(block, impl) {
      if (nir_block_num_preds(block) != 2)
         continue;
      nir_instr *first = nir_block_first_instr(block);
      while (first && (first->type == nir_instr_type_phi || first->type == nir_instr_type_alu ||
                       first->type == nir_instr_type_load_const))
         first = nir_instr_next(first);
      struct tile_vote vote;
      nir_def *initial, *step;
      if (!first || !match_tile_vote(first, bytes, &vote) ||
          !tile_vote_loop(block, &vote, &initial, &step))
         continue;
      nir_foreach_pred(pred, block) {
         if (pred->successors[1] || exec_list_is_empty(&pred->instr_list))
            continue;
         nir_instr *end = nir_block_last_instr(pred);
         while (end && (end->type == nir_instr_type_alu || end->type == nir_instr_type_load_const))
            end = nir_instr_prev(end);
         if (!tile_barrier(end))
            continue;
         nir_instr *prior = nir_instr_prev(end);
         if (prior && prior->type == nir_instr_type_intrinsic &&
             nir_instr_as_intrinsic(prior)->intrinsic == nir_intrinsic_load_shared)
            continue;
         nir_instr_remove(end);
         progress = true;
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* Keep the visible clear and joins. The next round of constant
 * folding can expose another empty vote as a literal atomic OR(0). */
static bool
fold_empty_tile_votes(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   if (!impl->structured || nir->info.shared_size < 4)
      return false;
   bool progress = false;
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         struct tile_vote vote;
         if (!match_vote_sequence(instr, nir->info.shared_size, &vote, true)) {
            nir_def *init, *step;
            if (!match_tile_vote(instr, nir->info.shared_size, &vote) ||
                !tile_vote_loop(block, &vote, &init, &step) ||
                !nir_def_is_const(init) || nir_scalar_as_bool(nir_get_scalar(init, 0)))
               continue;
         }
         nir_def_replace(&vote.load->def, nir_instr_as_intrinsic(instr)->src[0].ssa);
         nir_instr_remove(vote.op);
         progress = true;
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* A workgroup loop partitions its initial mask into pending and
 * completed lanes. Each iteration sends exactly the retiring lanes
 * from one set to the other. At the sole exit no pending bit is set,
 * so the completed mask there is precisely the initial mask. Process
 * inner loops first to expose the same partition in the parent. */
static bool
forward_tile_completion(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   if (!impl->structured || nir->info.shared_size < 4)
      return false;
   nir_metadata_require(impl, nir_metadata_dominance);
   bool progress = false;
   nir_foreach_block_reverse(block, impl) {
      nir_def *initial, *step;
      nir_loop *loop = NULL;
      struct tile_vote vote;
      nir_foreach_instr(instr, block) {
         if (match_tile_vote(instr, nir->info.shared_size, &vote) &&
             (loop = tile_vote_loop(block, &vote, &initial, &step)))
            break;
      }
      if (!loop)
         continue;
      nir_def *live = vote.predicate;
      if (nir_block_num_preds(nir_loop_successor_block(loop)) != 1 ||
          tile_operand(step, nir_op_iand, 0) != live)
         continue;
      nir_def *keep = tile_operand(step, nir_op_iand, 1);
      if (!keep)
         continue;
      nir_foreach_phi(phi, block) {
         nir_def *done = &phi->def, *start, *update;
         if (done->num_components != 1 || done->bit_size != 1 ||
             tile_recurrence(done, &start, &update) != loop ||
             !nir_def_is_const(start) || nir_scalar_as_bool(nir_get_scalar(start, 0)) ||
             tile_operand(update, nir_op_ior, 1) != done)
            continue;
         nir_def *retire = tile_operand(update, nir_op_ior, 0);
         nir_def *stop = tile_operand(retire, nir_op_iand, 1);
         if (!stop || tile_operand(retire, nir_op_iand, 0) != live ||
             (tile_operand(keep, nir_op_inot, 0) != stop && tile_operand(stop, nir_op_inot, 0) != keep))
            continue;
         nir_foreach_use_including_if_safe(src, done) {
            if (nir_block_dominates(nir_loop_successor_block(loop), nir_src_get_block(src))) {
               nir_src_rewrite(src, initial);
               progress = true;
            }
         }
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* Following reductions through nested loops pays off when they also
 * drive lane compaction. Without a ballot the extra optimization
 * rounds can lengthen live ranges for very little saved work. */
static bool
tile_has_ballot(nir_shader *nir)
{
   nir_foreach_block(block, nir_shader_get_entrypoint(nir)) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_intrinsic &&
             nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_ballot)
            return true;
      }
   }
   return false;
}
