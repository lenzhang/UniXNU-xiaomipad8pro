/* SPDX-License-Identifier: MIT */
#pragma once

#include "tile_records.h"
#include "tile_votes.h"

/* A dense array of (payload, valid) records can instead store the masked
 * payload when every reader does exactly valid != 0 ? payload : 0.
 * No arithmetic is reassociated. Check both directions of the use graph:
 * neither the raw payload nor the validity bit may escape an exchange. */
struct payload_access {
   nir_intrinsic_instr *op;
   nir_def *peer;
   nir_intrinsic_instr *tag_store;
};

static bool
masked_pair(nir_instr *use, nir_intrinsic_instr *source,
            struct payload_access *reads, unsigned count, unsigned width)
{
   if (use->type != nir_instr_type_alu)
      return false;
   nir_def *sel = &nir_instr_as_alu(use)->def;
   nir_def *test = tile_operand(sel, nir_op_bcsel, 0);
   nir_def *tag = tile_operand(test, nir_op_ine, 0);
   nir_def *word = tile_operand(sel, nir_op_bcsel, 1);
   if (!tag || !word || sel->num_components != 1 || test->num_components != 1 ||
       !air_literal(tile_operand(test, nir_op_ine, 1), 0) ||
       !air_literal(tile_operand(sel, nir_op_bcsel, 2), 0) ||
       (tag != &source->def && word != &source->def))
      return false;
   bool seen_tag = false, seen_word = false;
   for (unsigned i = 0; i < count; ++i) {
      nir_intrinsic_instr *load = reads[i].op;
      if (load->src[0].ssa != source->src[0].ssa)
         continue;
      if (nir_intrinsic_base(load) == width)
         seen_tag |= tag == &load->def;
      else
         seen_word |= word == &load->def;
   }
   return seen_tag && seen_word;
}

static bool
masked_readers(struct payload_access *reads, unsigned count, unsigned width)
{
   for (unsigned i = 0; i < count; ++i) {
      nir_intrinsic_instr *load = reads[i].op;
      nir_foreach_use_including_if(src, &load->def) {
         if (nir_src_is_if(src))
            return false;
         nir_instr *use = nir_src_use_instr(src);
         if (nir_intrinsic_base(load) == width) {
            if (use->type != nir_instr_type_alu || nir_instr_as_alu(use)->op != nir_op_ine)
               return false;
            nir_foreach_use_including_if(mask, &nir_instr_as_alu(use)->def) {
               if (nir_src_is_if(mask) || !masked_pair(nir_src_use_instr(mask), load, reads, count, width))
                  return false;
            }
         } else if (!masked_pair(use, load, reads, count, width)) {
            return false;
         }
      }
   }
   return true;
}

/* Prove disjointness from the suffix before removing bounds checks or
 * vectorizing. Accept guarded scalar traffic and pure lane expressions. */
static bool
below_records(nir_intrinsic_instr *op, unsigned base, unsigned size, unsigned wave)
{
   bool store = op->intrinsic == nir_intrinsic_store_shared;
   nir_def *addr = op->src[store].ssa;
   uint64_t end = (uint64_t)nir_intrinsic_base(op) + 4;
   if (end > base)
      return false;
   nir_def *guard = NULL, *index = addr;
   nir_block *block = op->instr.block;
   if (store && block->cf_node.parent->type == nir_cf_node_if) {
      nir_if *branch = nir_cf_node_as_if(block->cf_node.parent);
      if (block == nir_if_first_then_block(branch))
         guard = branch->condition.ssa;
   } else if (!store && air_literal(tile_operand(addr, nir_op_bcsel, 2), 0)) {
      guard = tile_operand(addr, nir_op_bcsel, 0);
      index = tile_operand(addr, nir_op_bcsel, 1);
   }
   uint32_t limit;
   if (index && tile_operand(guard, nir_op_uge, 1) == index &&
       tile_literal(tile_operand(guard, nir_op_uge, 0), &limit) && limit <= base - end)
      return true;
   for (unsigned x = 0; x < size; ++x) {
      uint32_t word;
      if (!lane_word(op, x, wave, base, &word))
         return false;
   }
   return true;
}

static nir_def *
payload_peer(nir_intrinsic_instr *load, unsigned base, unsigned stride, unsigned size, unsigned wave)
{
   nir_def *addr = load->src[0].ssa;
   nir_def *mul = tile_operand(addr, nir_op_iadd, 1);
   nir_def *peer = tile_operand(mul, nir_op_imul, 0);
   if (!peer || !air_literal(tile_operand(addr, nir_op_iadd, 0), base) ||
       !air_literal(tile_operand(mul, nir_op_imul, 1), stride))
      return NULL;
   for (unsigned x = 0; x < size; ++x) {
      unsigned budget = 64;
      uint32_t i;
      if (!lane_value(nir_get_scalar(peer, 0), x, wave, &budget, &i) || i >= size)
         return NULL;
   }
   return peer;
}

static bool
pack_tile_payload(nir_shader *nir, unsigned wave, unsigned width)
{
   unsigned size = nir->info.workgroup_size[0], bytes = nir->info.shared_size;
   unsigned stride = width + 4;
   if (!size || size > 1024 || nir->info.workgroup_size_variable ||
       nir->info.workgroup_size[1] != 1 || nir->info.workgroup_size[2] != 1 ||
       !wave || !width || width > 16 || width % 4 || bytes < size * stride || bytes % 4)
      return false;
   unsigned base = bytes - size * stride;
   struct payload_access plan[512];
   unsigned n = 0, exchanges = 0;
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic || !nir_is_shared_access(nir_instr_as_intrinsic(instr)))
            continue;
         nir_intrinsic_instr *op = nir_instr_as_intrinsic(instr);
         struct tile_vote vote;
         if (match_tile_vote(instr, bytes, &vote) || match_vote_sequence(instr, bytes, &vote, true)) {
            uint32_t word;
            if (!vote_word(op, &word) || word != base || op->src[0].ssa->bit_size != 32 ||
                op->src[0].ssa->num_components != 1 || vote.op == NULL ||
                nir_instr_as_intrinsic(vote.op)->def.bit_size != 32)
               return false;
            instr = &vote.load->instr;
            continue;
         }
         bool store = op->intrinsic == nir_intrinsic_store_shared;
         if ((!store && op->intrinsic != nir_intrinsic_load_shared) || nir_intrinsic_access(op))
            return false;
         nir_def *data = store ? op->src[0].ssa : &op->def;
         if (data->bit_size != 32 || !data->num_components || data->num_components > 4 ||
             (store && nir_intrinsic_write_mask(op) != BITFIELD_MASK(data->num_components)))
            return false;
         if (data->num_components == 1 && below_records(op, base, size, wave))
            continue;
         if (!store || nir_intrinsic_base(op) || n == ARRAY_SIZE(plan))
            return false;
         for (unsigned x = 0; x < size; ++x) {
            uint32_t word;
            if (!lane_word(op, x, wave, bytes, &word) || word * 4 != base + x * stride)
               return false;
         }
         plan[n++] = (struct payload_access){ .op = op };
         /* Fully forwarded lane exchanges may leave a write to field
          * zero. Every remaining suffix read follows a complete overwrite
          * and a workgroup barrier, including the atomic vote sequences. */
         if (data->num_components == 1)
            continue;
         nir_intrinsic_instr *tag = exchange_access(next_exchange_op(instr), nir_intrinsic_store_shared);
         if (data->num_components * 4 != width || !tag || tag->src[1].ssa != op->src[1].ssa ||
             nir_intrinsic_base(tag) != width)
            return false;
         plan[n - 1].tag_store = tag;
         nir_instr *join = next_exchange_op(&tag->instr);
         if (!tile_barrier(join))
            return false;
         unsigned first = n;
         for (instr = next_exchange_op(join); !tile_barrier(instr); instr = next_exchange_op(instr)) {
            nir_intrinsic_instr *load = exchange_access(instr, nir_intrinsic_load_shared);
            if (!load || nir_intrinsic_base(load) > width || nir_intrinsic_base(load) % 4 ||
                n == ARRAY_SIZE(plan))
               return false;
            nir_def *peer = payload_peer(load, base, stride, size, wave);
            if (!peer)
               return false;
            plan[n++] = (struct payload_access){ .op = load, .peer = peer };
         }
         if (first == n || !masked_readers(plan + first, n - first, width))
            return false;
         ++exchanges;
      }
   }
   if (!exchanges)
      return false;

   nir_builder b = nir_builder_create(impl);
   for (unsigned i = 0; i < n; ++i) {
      nir_intrinsic_instr *op = plan[i].op, *tag = plan[i].tag_store;
      nir_def *lane = plan[i].peer;
      b.cursor = nir_before_instr(&op->instr);
      if (tag) {
         b.cursor = nir_before_instr(&tag->instr);
         lane = nir_channel(&b, nir_load_local_invocation_id(&b), 0);
         nir_def *valid = nir_ine_imm(&b, tag->src[0].ssa, 0);
         nir_def *value = nir_bcsel(&b, valid, op->src[0].ssa, nir_imm_zero(&b, width / 4, 32));
         nir_def *addr = nir_iadd_imm(&b, nir_imul_imm(&b, lane, width), base);
         nir_store_shared(&b, value, addr, .align_mul = 4);
         nir_instr_remove(&tag->instr);
         nir_instr_remove(&op->instr);
      } else if (!lane) {
         nir_instr_remove(&op->instr);
      } else if (nir_intrinsic_base(op) == width) {
         nir_def_replace(&op->def, nir_imm_int(&b, 1));
      } else {
         nir_def *addr = nir_iadd_imm(&b, nir_imul_imm(&b, lane, width), base);
         nir_src_rewrite(&op->src[0], addr);
         nir_intrinsic_set_align_mul(op, 4);
         nir_intrinsic_set_align_offset(op, 0);
      }
   }
   nir->info.shared_size = base + size * width;
   return nir_progress(true, impl, nir_metadata_control_flow);
}
