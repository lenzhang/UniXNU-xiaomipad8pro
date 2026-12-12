/* SPDX-License-Identifier: MIT */
#pragma once

#include "tile_exchanges.h"

/* A disabled peer may be replaced by the current lane for the address
 * calculation, then masked again on every use of the loaded data. Only
 * look through copies in this block, never a loop or another lane. */
static bool
masked_record(nir_def *def, nir_def *guard, unsigned *budget)
{
   nir_foreach_use_including_if(src, def) {
      if (!*budget || nir_src_is_if(src))
         return false;
      --*budget;
      nir_instr *use = nir_src_use_instr(src);
      if (use->type != nir_instr_type_alu || use->block != nir_def_block(def))
         return false;
      nir_alu_instr *alu = nir_instr_as_alu(use);
      if (alu->op == nir_op_mov) {
         if (!masked_record(&alu->def, guard, budget))
            return false;
      } else if (alu->op != nir_op_bcsel || alu->src[0].src.ssa != guard ||
                 src != &alu->src[1].src) {
         return false;
      }
   }
   return true;
}

/* Match the offset of the flag and the selected offset of the payload:
 * base + peer * stride, base + (valid ? peer : self) * stride.
 * Both use the very same operands on the true path. */
static nir_def *
record_address(nir_intrinsic_instr *load)
{
   nir_def *addr = load->src[0].ssa;
   nir_def *mul = tile_operand(addr, nir_op_iadd, 1);
   nir_def *sel = tile_operand(mul, nir_op_imul, 0);
   nir_def *guard = tile_operand(sel, nir_op_bcsel, 0);
   nir_def *flag = tile_operand(guard, nir_op_ine, 0);
   nir_intrinsic_instr *tag = flag ? exchange_access(nir_def_instr(flag), nir_intrinsic_load_shared) : NULL;
   if (!tag || tag->instr.block != load->instr.block)
      return NULL;
   nir_def *other = tag->src[0].ssa;
   nir_def *product = tile_operand(other, nir_op_iadd, 1);
   nir_def *peer = tile_operand(sel, nir_op_bcsel, 1);
   nir_def *base = tile_operand(addr, nir_op_iadd, 0);
   nir_def *stride = tile_operand(mul, nir_op_imul, 1);
   unsigned budget = 32;
   if (!peer || !base || !stride || tile_operand(other, nir_op_iadd, 0) != base ||
       tile_operand(product, nir_op_imul, 0) != peer ||
       tile_operand(product, nir_op_imul, 1) != stride ||
       !masked_record(&load->def, guard, &budget))
      return NULL;
   return other;
}

/* Prove every redirected access reads an ordinary, fully written record.
 * The two workgroup barriers remain in place. No memory operation other
 * than these record stores and ordinary reads can intervene. */
static bool
forward_record_addresses(nir_shader *nir, unsigned wave)
{
   const unsigned size = nir->info.workgroup_size[0], bytes = nir->info.shared_size;
   if (!size || size > 1024 || nir->info.workgroup_size_variable ||
       nir->info.workgroup_size[1] != 1 || nir->info.workgroup_size[2] != 1 || !wave)
      return false;
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool progress = false;
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *store = nir_instr_as_intrinsic(instr);
         if (store->intrinsic != nir_intrinsic_store_shared || nir_intrinsic_access(store) ||
             store->src[0].ssa->bit_size != 32 || store->num_components > 4 ||
             nir_intrinsic_write_mask(store) != BITFIELD_MASK(store->num_components) ||
             nir_intrinsic_base(store))
            continue;
         const unsigned words = store->num_components + 1;
         const unsigned stride = 4 * words;
         nir_intrinsic_instr *tag = exchange_access(next_exchange_op(instr), nir_intrinsic_store_shared);
         if (!tag || tag->src[1].ssa != store->src[1].ssa || nir_intrinsic_base(tag) != stride - 4)
            continue;
         nir_instr *start = next_exchange_op(&tag->instr);
         if (!tile_barrier(start))
            continue;
         nir_instr *end = next_exchange_op(start);
         while (end && end->type == nir_instr_type_intrinsic &&
                nir_instr_as_intrinsic(end)->intrinsic == nir_intrinsic_load_shared &&
                !nir_intrinsic_access(nir_instr_as_intrinsic(end)))
            end = next_exchange_op(end);
         if (!tile_barrier(end))
            continue;
         uint32_t first;
         if (!lane_word(store, 0, wave, bytes, &first) || (uint64_t)first * 4 + size * stride > bytes)
            continue;
         bool dense = true;
         for (unsigned x = 1; x < size; ++x) {
            uint32_t word;
            if (!lane_word(store, x, wave, bytes, &word) || word != first + words * x) {
               dense = false;
               break;
            }
         }
         if (!dense)
            continue;
         for (nir_instr *i = next_exchange_op(start); i != end; i = next_exchange_op(i)) {
            nir_intrinsic_instr *load = nir_instr_as_intrinsic(i);
            unsigned base = nir_intrinsic_base(load);
            if (load->def.bit_size != 32 || base % 4 || load->def.num_components > store->num_components ||
                base > 4u * (store->num_components - load->def.num_components))
               continue;
            nir_def *addr = record_address(load);
            if (!addr)
               continue;
            bool valid = true;
            for (unsigned x = 0; x < size; ++x) {
               uint32_t offset;
               unsigned budget = 64;
               if (!lane_value(nir_get_scalar(addr, 0), x, wave, &budget, &offset) ||
                   offset < first * 4 || offset >= first * 4 + size * stride ||
                   (offset - first * 4) % stride) {
                  valid = false;
                  break;
               }
            }
            if (valid) {
               nir_src_rewrite(&load->src[0], addr);
               nir_intrinsic_set_align_mul(load, 4);
               nir_intrinsic_set_align_offset(load, 0);
               progress = true;
            }
         }
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* If the fixed bits in a peer index are all clear in the variable
 * part, OR is addition. Put that constant displacement into the
 * shared read so different columns can reuse one address register.
 * Prove the split and the full byte range in every lane. */
static bool
factor_record_read(nir_builder *b, nir_intrinsic_instr *load, void *data)
{
   if (load->intrinsic != nir_intrinsic_load_shared || nir_intrinsic_access(load) ||
       load->def.bit_size != 32 || nir_intrinsic_align_mul(load) < 4 ||
       (nir_intrinsic_align_offset(load) & 3))
      return false;
   nir_def *addr = load->src[0].ssa;
   nir_def *base = tile_operand(addr, nir_op_iadd, 0);
   nir_def *mul = tile_operand(addr, nir_op_iadd, 1);
   nir_def *peer = tile_operand(mul, nir_op_imul, 0);
   nir_def *part = tile_operand(peer, nir_op_ior, 1);
   uint32_t fixed, mask, stride;
   if (!base || addr->bit_size != 32 || !tile_literal(tile_operand(mul, nir_op_imul, 1), &stride) ||
       !tile_literal(tile_operand(peer, nir_op_ior, 0), &fixed) || !fixed ||
       !tile_literal(tile_operand(part, nir_op_iand, 1), &mask) || (fixed & mask))
      return false;
   uint64_t offset = (uint64_t)fixed * stride + nir_intrinsic_base(load);
   if (offset > 4095 || (offset & 3))
      return false;
   const unsigned wave = *(unsigned *)data;
   unsigned bytes = b->shader->info.shared_size;
   for (unsigned x = 0; x < b->shader->info.workgroup_size[0]; ++x) {
      uint32_t word;
      if (!lane_word(load, x, wave, bytes, &word) || 4 * word < offset ||
          4 * word + load->def.num_components * 4 > bytes)
         return false;
   }
   b->cursor = nir_before_instr(&load->instr);
   nir_def *root = nir_iadd(b, base, nir_imul_imm(b, part, stride));
   nir_src_rewrite(&load->src[0], root);
   nir_intrinsic_set_base(load, offset);
   nir_intrinsic_set_align_mul(load, 4);
   nir_intrinsic_set_align_offset(load, 0);
   return true;
}
