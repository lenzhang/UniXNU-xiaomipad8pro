/* SPDX-License-Identifier: MIT */
#pragma once

#include "air_reads.h"

/* Repeated neighborhoods can form (center + dx) + dy on one path
 * and (center + dy) + dx on another. Match the common center and
 * the two exchanged scalar offsets. Integer addition is associative
 * modulo 2^32. Rewrite just the index, leaving bounds and storage
 * operations in place for ordinary dominance-based CSE. */
static bool
same_tap_sum(nir_def *a, nir_def *b)
{
   nir_def *x = tile_operand(a, nir_op_iadd, 0);
   nir_def *y = tile_operand(b, nir_op_iadd, 0);
   nir_def *center = tile_operand(x, nir_op_iadd, 0);
   nir_def *dx = tile_operand(x, nir_op_iadd, 1);
   nir_def *dy = tile_operand(y, nir_op_iadd, 1);
   if (!center || !dx || !dy ||
       nir_def_as_alu(y)->no_signed_wrap || nir_def_as_alu(y)->no_unsigned_wrap ||
       nir_def_as_alu(b)->no_signed_wrap || nir_def_as_alu(b)->no_unsigned_wrap)
      return false;
   return center == tile_operand(y, nir_op_iadd, 0) &&
          dx == tile_operand(b, nir_op_iadd, 1) && dy == tile_operand(a, nir_op_iadd, 1);
}

static bool
reuse_packed_taps(nir_shader *nir, unsigned cached)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_metadata_require(impl, nir_metadata_dominance);
   struct tap {
      nir_def *desc, *size, *index;
      nir_block *block;
   } seen[64];
   unsigned count = 0;
   bool progress = false;
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *load = nir_instr_as_intrinsic(instr);
         bool packed = false;
         if (!air_tap_word(load, cached, &packed) || !packed)
            continue;
         nir_def *addr = tile_operand(load->src[1].ssa, nir_op_iand, 0);
         nir_def *guard = tile_operand(addr, nir_op_bcsel, 0);
         nir_def *size = tile_operand(guard, nir_op_ult, 1);
         nir_def *index = tile_operand(guard, nir_op_ult, 0);
         if (!index || nir_def_block(index) != block || !tile_operand(index, nir_op_iadd, 0))
            continue;
         for (unsigned i = 0; i < count; ++i) {
            if (seen[i].desc == load->src[0].ssa && seen[i].size == size &&
                seen[i].block != block && nir_block_dominates(seen[i].block, block) &&
                same_tap_sum(index, seen[i].index)) {
               nir_def_rewrite_uses(index, seen[i].index);
               progress = true;
               break;
            }
         }
         if (count < ARRAY_SIZE(seen) && !nir_def_is_unused(index))
            seen[count++] = (struct tap){ load->src[0].ssa, size, index, block };
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* x - zext(lo(x) & mask) clears exactly those bits. Each bit
 * subtracted was already set, so no borrow reaches any other bit,
 * including the high word of a 64-bit address. */
static bool
fold_masked_subtract(nir_builder *b, nir_alu_instr *alu, void *unused)
{
   nir_def *def = &alu->def;
   if (def->num_components != 1 || def->bit_size != 64 || alu->op != nir_op_iadd)
      return false;
   nir_def *x = tile_operand(def, nir_op_iadd, 0);
   nir_def *pack = tile_operand(tile_operand(def, nir_op_iadd, 1), nir_op_ineg, 0);
   nir_def *lo = tile_operand(pack, nir_op_pack_64_2x32_split, 0);
   uint32_t mask;
   if (!x || !air_literal(tile_operand(pack, nir_op_pack_64_2x32_split, 1), 0) ||
       !tile_literal(tile_operand(lo, nir_op_iand, 1), &mask))
      return false;
   nir_def *value = tile_operand(lo, nir_op_iand, 0);
   nir_def *offset = tile_operand(x, nir_op_u2u64, 0);
   b->cursor = nir_before_instr(&alu->instr);
   if (tile_operand(value, nir_op_unpack_64_2x32_split_x, 0) == x) {
      nir_def_replace(def, nir_iand_imm(b, x, ~(uint64_t)mask));
      return true;
   }
   if (value && offset && offset->bit_size == 32) {
      /* Algebraic optimization may already have dropped a multiple
       * of the alignment from the low byte calculation. */
      if (value != offset) {
         nir_def *delta = tile_operand(offset, nir_op_iadd, 1);
         uint32_t shift;
         if (tile_operand(offset, nir_op_iadd, 0) != value ||
             !tile_literal(tile_operand(delta, nir_op_ishl, 1), &shift) ||
             shift >= 32 || mask >= (1u << shift))
            return false;
      }
      nir_def_replace(def, nir_u2u64(b, nir_iand_imm(b, offset, ~mask)));
      return true;
   }
   return false;
}

/* A single uniform alignment usually goes into the preamble.
 * Prefer the shorter address dependency chain for mixed packed
 * updates and reductions, where several addresses compete. */
static bool
has_atomic_reduction(nir_shader *nir)
{
   bool packed = false, other = false, store = false;
   nir_foreach_block(block, nir_shader_get_entrypoint(nir)) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic == nir_intrinsic_store_global_offset)
            store = true;
         if (intr->intrinsic == nir_intrinsic_global_atomic) {
            packed |= nir_intrinsic_atomic_op(intr) == nir_atomic_op_ior;
            other |= nir_intrinsic_atomic_op(intr) != nir_atomic_op_iand &&
                     nir_intrinsic_atomic_op(intr) != nir_atomic_op_ior;
         }
      }
   }
   return packed && (other || store);
}

/* A minNum with a finite limit after maxNum(x, +0) is in
 * [0, limit] even for NaNs and infinities. The second upper bound
 * is redundant for unsigned conversion. Keep both original clamps
 * and the conversion, including the original rounding mode. */
static bool
fold_clamped_uint(nir_builder *b, nir_alu_instr *alu, void *unused)
{
   nir_def *def = &alu->def;
   if (def->bit_size != 32 || def->num_components != 1 || alu->op != nir_op_bcsel)
      return false;
   nir_def *nan = tile_operand(def, nir_op_bcsel, 0);
   nir_def *convert = tile_operand(def, nir_op_bcsel, 2);
   nir_def *outer = tile_operand(convert, nir_op_f2u32, 0);
   nir_def *inner = tile_operand(outer, nir_op_fmin, 0);
   nir_def *lower = tile_operand(inner, nir_op_fmin, 0);
   nir_def *abs = tile_operand(nan, nir_op_ult, 1);
   uint32_t hi, extra;
   if (!inner || !air_literal(tile_operand(def, nir_op_bcsel, 1), 0) ||
       !air_literal(tile_operand(nan, nir_op_ult, 0), 0x7f800000) ||
       !air_literal(tile_operand(abs, nir_op_iand, 1), 0x7fffffff) ||
       tile_operand(abs, nir_op_iand, 0) != inner ||
       !air_literal(tile_operand(lower, nir_op_fmax, 1), 0) ||
       !tile_literal(tile_operand(inner, nir_op_fmin, 1), &hi) ||
       !tile_literal(tile_operand(outer, nir_op_fmin, 1), &extra) ||
       hi > extra || extra >= 0x4f800000)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def_replace(def, nir_f2u32(b, inner));
   return true;
}

/* Overlap the first guarded word fetch with the entry branch.
 * A cached view has at least one complete word, including on lanes
 * that miss the branch. Only move the integer address prefix, a
 * first-word parameter and the independently checked tap. */
static bool
early_packed_word(nir_shader *nir, uint32_t cached)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_block *block = nir_start_block(impl);
   nir_if *branch = nir_block_get_following_if(block);
   if (!branch)
      return false;
   nir_block *then = nir_if_first_then_block(branch);
   nir_instr *end = NULL;
   unsigned count = 0;
   nir_foreach_instr(instr, then) {
      if (instr->type == nir_instr_type_load_const)
         continue;
      if (instr->type == nir_instr_type_alu) {
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         if (alu->no_signed_wrap || alu->no_unsigned_wrap)
            return false;
         if (alu->op == nir_op_uge || alu->op == nir_op_ult || alu->op == nir_op_bcsel ||
             alu->op == nir_op_imul || alu->op == nir_op_iadd || alu->op == nir_op_iand ||
             alu->op == nir_op_ishl || alu->op == nir_op_ushr || alu->op == nir_op_mov)
            continue;
         return false;
      }
      if (instr->type != nir_instr_type_intrinsic)
         return false;
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      if (intr->intrinsic == nir_intrinsic_load_ubo && nir_src_is_const(intr->src[0]) &&
          nir_src_is_const(intr->src[1]) && !nir_intrinsic_access(intr) &&
          air_literal(intr->src[0].ssa, PIANO_DIRECT_AIR_STORAGE_UBO))
         continue;
      if (intr->intrinsic == nir_intrinsic_bindless_resource_ir3 && nir_src_is_const(intr->src[0]))
         continue;
      if (intr->intrinsic != nir_intrinsic_load_ssbo ||
          nir_intrinsic_access(intr) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER))
         return false;
      bool packed = false;
      if (air_tap_word(intr, cached, &packed) && !packed) {
         end = instr;
         break;
      }
      if (count++ || !air_literal(intr->src[1].ssa, 0) || intr->def.num_components != 1 ||
          intr->def.bit_size != 32 || !nir_def_is_intrinsic(intr->src[0].ssa))
         return false;
      nir_intrinsic_instr *desc = nir_def_as_intrinsic(intr->src[0].ssa);
      uint32_t slot;
      if (desc->intrinsic != nir_intrinsic_bindless_resource_ir3 ||
          nir_intrinsic_desc_set(desc) != PIANO_DIRECT_STORAGE_SET ||
          !tile_literal(desc->src[0].ssa, &slot) || slot >= util_bitcount(cached))
         return false;
   }
   /* Simple one-branch kernels and stretches of independent
    * reads already give the scheduler work to overlap. */
   if (!end || !count || !nir_block_get_following_if(then))
      return false;
   nir_foreach_block(other, impl) {
      nir_foreach_instr(instr, other) {
         if (instr == end || instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic == nir_intrinsic_load_ssbo && !air_literal(intr->src[1].ssa, 0))
            return false;
      }
   }
   nir_foreach_instr_safe(instr, then) {
      nir_instr_move(nir_after_block(block), instr);
      if (instr == end)
         break;
   }
   return nir_progress(true, impl, nir_metadata_control_flow);
}

static bool
table_offset(nir_def *def)
{
   return def && nir_def_is_intrinsic(def) &&
          nir_def_as_intrinsic(def)->intrinsic == nir_intrinsic_load_deref;
}

/* Factor (x +/- dx) + (y +/- dy) * stride into a common center
 * plus or minus a table-selected displacement. Use modular operations
 * throughout and leave all memory addresses guarded. */
static bool
factor_tap_offsets(nir_builder *b, nir_alu_instr *alu, void *unused)
{
   if (alu->op != nir_op_iadd || alu->def.bit_size != 32 || alu->def.num_components != 1)
      return false;
   nir_def *xs = tile_operand(&alu->def, nir_op_iadd, 0);
   nir_def *row = tile_operand(&alu->def, nir_op_iadd, 1);
   nir_def *ys = tile_operand(row, nir_op_imul, 0);
   nir_def *stride = tile_operand(row, nir_op_imul, 1);
   if (!stride || !ys || !nir_def_is_alu(ys) || nir_def_as_alu(ys)->op != nir_op_iadd)
      return false;
   bool sub = tile_operand(tile_operand(xs, nir_op_iadd, 1), nir_op_ineg, 0) != NULL;
   nir_def *dx = tile_operand(xs, nir_op_iadd, sub);
   nir_def *dy = tile_operand(ys, nir_op_iadd, sub);
   if (sub) {
      dx = tile_operand(dx, nir_op_ineg, 0);
      dy = tile_operand(dy, nir_op_ineg, 0);
   }
   nir_def *x = tile_operand(xs, nir_op_iadd, !sub);
   if (!x || !table_offset(dx) || !table_offset(dy))
      return false;
   nir_alu_src *src = &nir_def_as_alu(ys)->src[!sub];
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *y = nir_channel(b, src->src.ssa, src->swizzle[0]);
   nir_def *center = nir_iadd(b, nir_imul(b, stride, y), x);
   nir_def *delta = nir_iadd(b, dx, nir_imul(b, dy, stride));
   nir_def_replace(&alu->def, nir_iadd(b, center, sub ? nir_ineg(b, delta) : delta));
   return true;
}

/* A selector can choose both the buffer and the byte offset.
 * When the current arm selects zero, even a failed bounds check
 * selects the same zero. Expose that constant to normal CSE. The
 * load stays on its original path with its original result mask. */
static bool
fold_branch_word_zero(nir_builder *b, nir_intrinsic_instr *load, void *unused)
{
   if (load->intrinsic != nir_intrinsic_load_ssbo ||
       nir_intrinsic_access(load) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER))
      return false;
   nir_block *block = load->instr.block;
   if (block->cf_node.parent->type != nir_cf_node_if)
      return false;
   nir_if *branch = nir_cf_node_as_if(block->cf_node.parent);
   const unsigned arm = block == nir_if_first_then_block(branch) ? 1 :
                        block == nir_if_first_else_block(branch) ? 2 : 0;
   if (!arm)
      return false;
   nir_def *addr = load->src[1].ssa;
   if (air_literal(tile_operand(addr, nir_op_iand, 1), ~3u))
      addr = tile_operand(addr, nir_op_iand, 0);
   if (!air_literal(tile_operand(addr, nir_op_bcsel, 2), 0))
      return false;
   nir_def *k = tile_operand(addr, nir_op_bcsel, 1);
   nir_def *zero = tile_operand(k, nir_op_bcsel, arm);
   if (!air_literal(zero, 0) || tile_operand(k, nir_op_bcsel, 0) != branch->condition.ssa)
      return false;
   nir_src_rewrite(&load->src[1], zero);
   return true;
}

/* AIR may retain the infinity arm of a power function after saturation.
 * Even with Inf/NaN preservation, fsat cannot return the +Inf bit pattern.
 * Keep the checks for zero, one and all unsaturated operands. */
static bool
fold_saturated_inf(nir_builder *b, nir_alu_instr *alu, void *unused)
{
   nir_def *v = &alu->def;
   if (alu->op != nir_op_ieq || v->num_components != 1 ||
       !tile_operand(tile_operand(v, nir_op_ieq, 0), nir_op_fsat, 0) ||
       !air_literal(tile_operand(v, nir_op_ieq, 1), 0x7f800000))
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def_replace(v, nir_imm_false(b));
   return true;
}

/* Share common arithmetic and constant driver parameters across the
 * resulting branches. GCM uses CAN_REORDER for global value numbering.
 * A reorderable storage read may still need its enclosing byte guard,
 * so pin those operations for the duration of this pass. */
static void
share_air_arithmetic(nir_shader *nir)
{
   struct util_dynarray pinned;
   util_dynarray_init(&pinned, NULL);
   nir_foreach_block(block, nir_shader_get_entrypoint(nir)) {
      nir_foreach_instr(i, block) {
         if (i->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(i);
         if (intr->intrinsic == nir_intrinsic_load_ubo &&
             nir_src_is_const(intr->src[0]) && nir_src_is_const(intr->src[1]))
            continue;
         if (nir_intrinsic_has_access(intr) && nir_intrinsic_can_reorder(intr)) {
            util_dynarray_append(&pinned, intr);
            nir_intrinsic_set_access(intr, nir_intrinsic_access(intr) | ACCESS_VOLATILE);
         }
      }
   }
   nir_opt_gcm(nir, true, false);
   util_dynarray_foreach(&pinned, nir_intrinsic_instr *, intr)
      nir_intrinsic_set_access(*intr, nir_intrinsic_access(*intr) & ~ACCESS_VOLATILE);
   util_dynarray_fini(&pinned);
}
