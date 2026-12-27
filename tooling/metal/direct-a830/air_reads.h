/* SPDX-License-Identifier: MIT */
#pragma once

#include "compiler.h"
#include "tile_predicates.h"

static bool
air_literal(nir_def *def, uint32_t value)
{
   uint32_t v;
   return tile_literal(def, &v) && v == value;
}

static nir_def *
air_word_index(nir_def *index)
{
   if (air_literal(tile_operand(index, nir_op_iadd, 0), 0))
      return tile_operand(index, nir_op_iadd, 1);
   return index;
}

static bool
air_record(nir_intrinsic_instr *intr, uint32_t *slot)
{
   nir_def *record = intr->src[0].ssa;
   if (!nir_def_is_const(record) || record->bit_size != 32 || record->num_components != 2 ||
       nir_scalar_as_uint(nir_get_scalar(record, 1)))
      return false;
   *slot = nir_scalar_as_uint(nir_get_scalar(record, 0));
   return true;
}

/* AIR computes a whole-vector predicate against the dword-truncated
 * length before reading individual words. Prove that predicate covers
 * the same binding, offset and width as the proposed vector load.
 * Rounding the byte offset down to a word cannot increase it. */
static bool
air_read_guard(nir_def *word, nir_def *guard, unsigned slot, unsigned width)
{
   if (!word || word->bit_size != 32 || word->num_components != 1)
      return false;
   bool shifted = air_literal(tile_operand(word, nir_op_ushr, 1), 2);
   nir_def *safe = shifted ? tile_operand(word, nir_op_ushr, 0) : word;
   if (!guard || tile_operand(safe, nir_op_bcsel, 0) != guard ||
       !air_literal(tile_operand(safe, nir_op_bcsel, 2), 0))
      return false;
   nir_def *offset = tile_operand(safe, nir_op_bcsel, 1);
   nir_def *enough = tile_operand(guard, nir_op_iand, 0);
   nir_def *fits = tile_operand(guard, nir_op_iand, 1);
   nir_op enough_op = width == 1 ? nir_op_ine : nir_op_uge;
   nir_def *bytes = tile_operand(enough, enough_op, 0);
   nir_def *last = tile_operand(fits, nir_op_uge, 0);
   nir_def *checked = tile_operand(fits, nir_op_uge, 1);
   if (shifted) {
      if (!offset || offset != checked)
         return false;
   } else {
      /* Constant folding can turn (p ? k : 0) >> 2 into p ? k/4 : 0. */
      uint32_t k;
      if (!tile_literal(checked, &k) || !air_literal(offset, k >> 2))
         return false;
   }
   if (!bytes || !air_literal(tile_operand(enough, enough_op, 1), width == 1 ? 0 : width) ||
       tile_operand(last, nir_op_iadd, 0) != bytes ||
       !air_literal(tile_operand(last, nir_op_iadd, 1), 0u - width))
      return false;
   nir_def *words = tile_operand(bytes, nir_op_ishl, 0);
   nir_def *len = tile_operand(words, nir_op_ushr, 0);
   if (!air_literal(tile_operand(bytes, nir_op_ishl, 1), 2) ||
       !air_literal(tile_operand(words, nir_op_ushr, 1), 2) ||
       !air_literal(tile_operand(len, nir_op_usub_sat, 1), 0))
      return false;
   nir_def *size = tile_operand(len, nir_op_usub_sat, 0);
   if (!size || !nir_def_is_intrinsic(size))
      return false;
   nir_intrinsic_instr *query = nir_def_as_intrinsic(size);
   uint32_t binding;
   return query->intrinsic == nir_intrinsic_get_ssbo_size &&
          air_record(query, &binding) && binding == slot;
}

/* The byte offset of a vector the AIR check `guard` already covers, or NULL.
 * Its index is in words (safe >> 2) or in a wider element's words
 * ((safe >> n) << (n - 2)), which start no higher than the checked offset.
 * The offset is the vector's own only where the guard holds. */
static nir_def *
air_guarded_offset(nir_builder *b, nir_def *word, nir_def *guard, unsigned slot, unsigned width)
{
   if (!guard)
      return NULL;
   if (tile_operand(word, nir_op_bcsel, 0) == guard)
      return air_read_guard(word, guard, slot, width) ?
             nir_ishl_imm(b, tile_operand(word, nir_op_bcsel, 1), 2) : NULL;
   uint32_t up = 0, down;
   nir_def *element = word;
   if (tile_literal(tile_operand(word, nir_op_ishl, 1), &up))
      element = tile_operand(word, nir_op_ishl, 0);
   nir_def *safe = tile_operand(element, nir_op_ushr, 0);
   if (!safe || !tile_literal(tile_operand(element, nir_op_ushr, 1), &down) ||
       down < 2 || down > 4 || up != down - 2 ||
       !air_read_guard(nir_ushr_imm(b, safe, 2), guard, slot, width))
      return NULL;
   return nir_iand_imm(b, tile_operand(safe, nir_op_bcsel, 1), ~BITFIELD_MASK(down));
}

/* Dispatch guarantees at least one complete word for an ISAM view.
 * A failed AIR check selects that first word. The AIR result mask
 * remains intact. Never assume this for streaming or alias fallbacks. */
static bool
air_checked_word(nir_def *index, unsigned slot)
{
   nir_def *word = air_word_index(index);
   nir_def *safe = tile_operand(word, nir_op_ushr, 0);
   nir_def *guard = tile_operand(safe ? safe : word, nir_op_bcsel, 0);
   /* A byte or half may occupy only part of the word. The guard
    * measures a multiple of four bytes, so every valid starting
    * byte has a complete containing word. */
   return air_read_guard(word, guard, slot, 4) ||
          air_read_guard(word, guard, slot, 2) ||
          air_read_guard(word, guard, slot, 1);
}

static nir_def *
air_result_guard(nir_def *value)
{
   nir_def *guard = NULL;
   nir_foreach_use_including_if(src, value) {
      if (nir_src_is_if(src) || nir_src_use_instr(src)->type != nir_instr_type_alu)
         return NULL;
      nir_alu_instr *sel = nir_instr_as_alu(nir_src_use_instr(src));
      if (guard || sel->op != nir_op_bcsel || src != &sel->src[1].src)
         return NULL;
      guard = sel->src[0].src.ssa;
   }
   if (!guard || guard->num_components != 1)
      return NULL;
   return guard;
}

/* Run before Direct adds its per-access bounds check. Restrict the
 * combine to straight-line, ordinary read-only words with one masked
 * result. The normal lowering still checks the entire vector before
 * issuing any access, including for empty and truncated views. */
static bool
join_air_reads(nir_builder *b, nir_alu_instr *vec, void *data)
{
   if ((vec->op != nir_op_vec4 && vec->op != nir_op_vec3 && vec->op != nir_op_vec2) ||
       vec->def.bit_size != 32)
      return false;
   nir_def *guard = air_result_guard(&vec->def);
   if (!guard)
      return false;
   unsigned n = vec->def.num_components;
   nir_def *record = NULL;
   nir_def *base = vec->src[0].src.ssa;
   if (!nir_def_is_intrinsic(base) || nir_def_as_intrinsic(base)->intrinsic != nir_intrinsic_load_ssbo)
      return false;
   nir_def *word = air_word_index(nir_def_as_intrinsic(base)->src[1].ssa);
   nir_instr *cursor = &vec->instr;
   for (unsigned i = n; i-- > 0;) {
      nir_def *src = vec->src[i].src.ssa;
      if (src->num_components != 1 || !nir_def_is_intrinsic(src))
         return false;
      nir_intrinsic_instr *load = nir_def_as_intrinsic(src);
      uint32_t slot;
      if (load->intrinsic != nir_intrinsic_load_ssbo || nir_intrinsic_access(load) ||
          nir_intrinsic_align_mul(load) < 4 || (nir_intrinsic_align_offset(load) & 3) ||
          nir_intrinsic_offset_shift(load) != 2 || !air_record(load, &slot) ||
          slot >= 32 || !(*(const uint32_t *)data & (1u << slot)))
         return false;
      nir_foreach_use_including_if(use, src)
         if (use != &vec->src[i].src)
            return false;
      do {
         cursor = nir_instr_prev(cursor);
      } while (cursor && (cursor->type == nir_instr_type_load_const ||
                          cursor->type == nir_instr_type_alu));
      if (cursor != &load->instr)
         return false;
      nir_def *idx = air_word_index(load->src[1].ssa);
      if (!idx || idx->num_components != 1 || idx->bit_size != 32)
         return false;
      if (!i) {
         if (!air_read_guard(word, guard, slot, 4 * n))
            return false;
      } else if (tile_operand(idx, nir_op_iadd, 0) != word ||
                 !air_literal(tile_operand(idx, nir_op_iadd, 1), i)) {
         /* Constant folding distributes the component offset into
          * both arms of the select. Check both, including failure. */
         uint32_t k;
         if (tile_operand(word, nir_op_bcsel, 0) != guard ||
             !tile_literal(tile_operand(word, nir_op_bcsel, 1), &k) ||
             tile_operand(idx, nir_op_bcsel, 0) != guard ||
             !air_literal(tile_operand(idx, nir_op_bcsel, 1), k + i) ||
             !air_literal(tile_operand(idx, nir_op_bcsel, 2), i))
            return false;
      }
      if (record && nir_scalar_as_uint(nir_get_scalar(record, 0)) != slot)
         return false;
      record = load->src[0].ssa;
   }

   b->cursor = nir_before_instr(&vec->instr);
   nir_def_replace(&vec->def, nir_load_ssbo(b, n, 32, record, word,
                                           .align_mul = 4, .offset_shift = 2));
   return true;
}

static bool
air_aligned(nir_def *value, unsigned width)
{
   uint32_t shift;
   return tile_literal(tile_operand(air_word_index(value), nir_op_ishl, 1), &shift) &&
          (shift & 31) >= util_logbase2(width);
}

/* When both endpoints are multiples of the access width, a strict
 * unsigned inequality implies at least one width of separation.
 * No addition or subtraction can wrap. For constant offsets
 * form the exclusive end in host u64 so it cannot wrap. */
static bool
fold_air_span(nir_builder *b, nir_alu_instr *alu, void *unused)
{
   if (alu->op != nir_op_iand || alu->def.bit_size != 1 || alu->def.num_components != 1)
      return false;
   nir_def *enough = tile_operand(&alu->def, nir_op_iand, 0);
   nir_def *fits = tile_operand(&alu->def, nir_op_iand, 1);
   nir_def *last = tile_operand(fits, nir_op_uge, 0);
   nir_def *offset = tile_operand(fits, nir_op_uge, 1);
   nir_def *bytes = tile_operand(last, nir_op_iadd, 0);
   uint32_t delta;
   if (!offset || !bytes || !tile_literal(tile_operand(last, nir_op_iadd, 1), &delta) || !delta)
      return false;
   uint32_t width = 0u - delta;
   nir_op op = width == 1 ? nir_op_ine : nir_op_uge;
   if (tile_operand(enough, op, 0) != bytes ||
       !air_literal(tile_operand(enough, op, 1), width == 1 ? 0 : width))
      return false;

   b->cursor = nir_before_instr(&alu->instr);
   uint32_t k;
   if (tile_literal(offset, &k)) {
      uint64_t end = (uint64_t)k + width;
      nir_def_replace(&alu->def, end > UINT32_MAX ? nir_imm_false(b) : nir_uge_imm(b, bytes, end));
   } else if (width == 1 || ((width == 2 || width == 4) &&
                             air_aligned(bytes, width) && air_aligned(offset, width))) {
      nir_def_replace(&alu->def, nir_ult(b, offset, bytes));
   } else {
      return false;
   }
   return true;
}

/* Common immutable parameter reads across separate guarded tap blocks.
 * Before lowering, the only use is the true arm of the same predicate
 * that selects the constant word index. On false its value is dead. On
 * true the original whole span fits. Keep each result mask and let
 * Direct guard the single constant load independently, even for lanes
 * which originally reached neither tap. Never speculate an alias fallback. */
struct air_parameters {
   uint32_t cached;
   struct {
      uint32_t slot, word;
      nir_def *first, *common;
   } reads[32];
   unsigned count;
};

static bool
share_air_parameters(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct air_parameters *params = data;
   uint32_t slot, word;
   if (intr->intrinsic != nir_intrinsic_load_ssbo || nir_intrinsic_access(intr) ||
       !b->impl->function->is_entrypoint)
      return false;
   unsigned n = intr->def.num_components;
   if (intr->def.bit_size != 32 || n < 2 || n > 4 || nir_intrinsic_offset_shift(intr) != 2 ||
       nir_intrinsic_align_mul(intr) < 4 || (nir_intrinsic_align_offset(intr) & 3) ||
       !air_record(intr, &slot) || slot >= 32 || !(params->cached & (1u << slot)))
      return false;

   nir_def *idx = air_word_index(intr->src[1].ssa);
   nir_def *guard = air_result_guard(&intr->def);
   if (!tile_literal(tile_operand(idx, nir_op_bcsel, 1), &word) ||
       !air_read_guard(idx, guard, slot, 4 * n))
      return false;

   for (unsigned i = 0; i < params->count; ++i) {
      if (params->reads[i].slot != slot || params->reads[i].word != word ||
          params->reads[i].first->num_components != n)
         continue;
      if (!params->reads[i].common) {
         b->cursor = nir_before_impl(b->impl);
         nir_def *record = nir_imm_ivec2(b, slot, 0);
         params->reads[i].common = nir_load_ssbo(b, n, 32, record, nir_imm_int(b, word),
                                                .align_mul = 4, .offset_shift = 2);
         nir_def_rewrite_uses(params->reads[i].first, params->reads[i].common);
      }
      nir_def_rewrite_uses(&intr->def, params->reads[i].common);
      return true;
   }
   if (params->count < ARRAY_SIZE(params->reads)) {
      unsigned i = params->count++;
      params->reads[i].slot = slot;
      params->reads[i].word = word;
      params->reads[i].first = &intr->def;
   }
   return false;
}

/* Scalarization exposes more constant vector reads after the private
 * address expressions have folded. Share their guarded components only
 * when both joins see the identical condition and the first dominates.
 * Nothing is moved across a branch or speculated on a shorter view. */
static bool
reuse_air_components(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_metadata_require(impl, nir_metadata_dominance);
   struct air_component {
      nir_def *guard, *result;
      uint32_t binding, offset, width, channel;
   } reads[64];
   unsigned count = 0;
   bool progress = false;
   nir_foreach_block(block, impl) {
      nir_cf_node *prev = nir_cf_node_prev(&block->cf_node);
      if (!prev || prev->type != nir_cf_node_if)
         continue;
      nir_if *branch = nir_cf_node_as_if(prev);
      nir_block *then = nir_if_first_then_block(branch);
      nir_block *other = nir_if_first_else_block(branch);
      if (then != nir_if_last_then_block(branch) || other != nir_if_last_else_block(branch) ||
          !exec_list_is_empty(&other->instr_list) || nir_block_num_preds(block) != 2)
         continue;
      nir_def *guard = branch->condition.ssa;
      nir_foreach_phi(phi, block) {
         if (phi->def.num_components != 1 || phi->def.bit_size != 32 ||
             !air_literal(nir_phi_get_src_from_block(phi, other)->src.ssa, 0))
            continue;
         nir_def *v = nir_phi_get_src_from_block(phi, then)->src.ssa;
         if (!nir_def_is_alu(v) || nir_def_as_alu(v)->op != nir_op_mov)
            continue;
         nir_alu_src *src = &nir_def_as_alu(v)->src[0];
         if (!nir_def_is_intrinsic(src->src.ssa))
            continue;
         nir_intrinsic_instr *load = nir_def_as_intrinsic(src->src.ssa);
         uint32_t offset, binding;
         if (load->intrinsic != nir_intrinsic_load_ssbo || load->instr.block != then ||
             nir_intrinsic_access(load) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER) ||
             nir_intrinsic_offset_shift(load) || !tile_literal(load->src[1].ssa, &offset) ||
             !nir_def_is_intrinsic(load->src[0].ssa))
            continue;
         nir_intrinsic_instr *desc = nir_def_as_intrinsic(load->src[0].ssa);
         if (desc->intrinsic != nir_intrinsic_bindless_resource_ir3 ||
             nir_intrinsic_desc_set(desc) != PIANO_DIRECT_STORAGE_SET ||
             !tile_literal(desc->src[0].ssa, &binding))
            continue;

         unsigned i;
         for (i = 0; i < count; ++i) {
            if (reads[i].guard == guard && reads[i].binding == binding && reads[i].offset == offset &&
                reads[i].width == load->def.num_components && reads[i].channel == src->swizzle[0] &&
                nir_block_dominates(nir_def_block(reads[i].result), block)) {
               nir_def_rewrite_uses(&phi->def, reads[i].result);
               progress = true;
               break;
            }
         }
         if (i == count && count < ARRAY_SIZE(reads)) {
            reads[count++] = (struct air_component){
               guard, &phi->def, binding, offset, load->def.num_components, src->swizzle[0]
            };
         }
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* Recheck the actual post-optimization address at the point of motion.
 * Only a constant binding with a complete first word can use offset 0
 * on failure. The true arm must fit the same binding's truncated size.
 * Packed bytes round down after selecting, so k < B suffices for the
 * containing word when B is a multiple of four. */
static bool
air_tap_word(nir_intrinsic_instr *load, uint32_t cached, bool *packed)
{
   if (load->intrinsic != nir_intrinsic_load_ssbo || load->def.bit_size != 32 ||
       load->def.num_components != 1 || nir_intrinsic_offset_shift(load) ||
       nir_intrinsic_access(load) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER) ||
       !nir_def_is_intrinsic(load->src[0].ssa))
      return false;
   nir_intrinsic_instr *desc = nir_def_as_intrinsic(load->src[0].ssa);
   uint32_t slot;
   if (desc->intrinsic != nir_intrinsic_bindless_resource_ir3 ||
       nir_intrinsic_desc_set(desc) != PIANO_DIRECT_STORAGE_SET ||
       !tile_literal(desc->src[0].ssa, &slot))
      return false;

   nir_def *addr = load->src[1].ssa;
   bool round = air_literal(tile_operand(addr, nir_op_iand, 1), ~3u);
   if (round)
      addr = tile_operand(addr, nir_op_iand, 0);
   nir_def *guard = tile_operand(addr, nir_op_bcsel, 0);
   nir_def *k = tile_operand(addr, nir_op_bcsel, 1);
   if (!guard || !k || !air_literal(tile_operand(addr, nir_op_bcsel, 2), 0))
      return false;
   nir_def *bytes;
   if (tile_operand(guard, nir_op_ult, 0) == k) {
      if (!round && !air_aligned(k, 4))
         return false;
      bytes = tile_operand(guard, nir_op_ult, 1);
   } else {
      nir_def *enough = tile_operand(guard, nir_op_iand, 0);
      nir_def *fits = tile_operand(guard, nir_op_iand, 1);
      nir_def *last = tile_operand(fits, nir_op_uge, 0);
      bytes = tile_operand(enough, nir_op_uge, 0);
      uint32_t offset;
      if (!tile_literal(k, &offset) || (offset & 3) || tile_operand(fits, nir_op_uge, 1) != k ||
          !air_literal(tile_operand(enough, nir_op_uge, 1), 4) ||
          tile_operand(last, nir_op_iadd, 0) != bytes ||
          !air_literal(tile_operand(last, nir_op_iadd, 1), ~3u))
         return false;
   }

   nir_def *size = tile_operand(bytes, nir_op_iand, 0);
   if (!size || !nir_def_is_intrinsic(size) || !air_literal(tile_operand(bytes, nir_op_iand, 1), ~3u))
      return false;
   nir_intrinsic_instr *ubo = nir_def_as_intrinsic(size);
   uint32_t byte;
   if (ubo->intrinsic != nir_intrinsic_load_ubo ||
       !air_literal(ubo->src[0].ssa, PIANO_DIRECT_AIR_STORAGE_UBO) ||
       !tile_literal(ubo->src[1].ssa, &byte) || (byte & 15) != 8 || byte / 16 >= 32)
      return false;
   uint32_t bit = 1u << (byte / 16);
   if (!(cached & bit) || util_bitcount(cached & (bit - 1)) != slot)
      return false;
   *packed |= round;
   return true;
}

static bool
lift_air_taps(nir_shader *nir, uint32_t cached)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool progress = false;
   nir_foreach_block(block, impl) {
      nir_if *branch = nir_block_get_following_if(block);
      if (!branch)
         continue;
      nir_block *then = nir_if_first_then_block(branch);
      if (then != nir_if_last_then_block(branch) ||
          nir_if_first_else_block(branch) != nir_if_last_else_block(branch) ||
          !exec_list_is_empty(&nir_if_first_else_block(branch)->instr_list))
         continue;
      nir_instr *last = NULL;
      unsigned loads = 0;
      bool packed = false;
      nir_foreach_instr(instr, then) {
         if (instr->type == nir_instr_type_load_const)
            continue;
         if (instr->type == nir_instr_type_alu) {
            nir_op op = nir_instr_as_alu(instr)->op;
            if (op == nir_op_inot || op == nir_op_ineg || op == nir_op_uge || op == nir_op_ult ||
                op == nir_op_bcsel || op == nir_op_imul || op == nir_op_iadd || op == nir_op_iand ||
                op == nir_op_ishl || op == nir_op_ushr || op == nir_op_mov)
               continue;
            break;
         }
         if (instr->type != nir_instr_type_intrinsic)
            break;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic == nir_intrinsic_load_ubo &&
             nir_src_is_const(intr->src[0]) && nir_src_is_const(intr->src[1]) &&
             nir_src_as_uint(intr->src[0]) == PIANO_DIRECT_AIR_STORAGE_UBO &&
             !nir_intrinsic_access(intr))
            continue;
         if (intr->intrinsic == nir_intrinsic_bindless_resource_ir3)
            continue;
         if (!air_tap_word(intr, cached, &packed))
            break;
         ++loads;
         last = instr;
      }
      /* Amortize speculation over a chain of parameter and data
       * reads, or expose a packed byte extraction to if conversion. */
      if (!packed && loads < 2)
         continue;
      /* Leave store branches and dependent memory chains alone.
       * Early reads there can extend lifetimes without enabling a select. */
      nir_instr *tail = nir_instr_next(last);
      while (tail && (tail->type == nir_instr_type_alu || tail->type == nir_instr_type_load_const))
         tail = nir_instr_next(tail);
      /* A packed tap and its companion can overlap the branch
       * ahead of a private table lookup. Keep the lookup inside. */
      if (tail && !(packed && loads >= 2 && tail->type == nir_instr_type_deref &&
                    nir_deref_mode_is(nir_instr_as_deref(tail), nir_var_function_temp)))
         continue;
      /* Exposing a large straight-line tap can make a previously
       * branchy loop unrollable. Avoid duplicating its live loads. */
      if (loads >= 4 && block->cf_node.parent->type == nir_cf_node_loop) {
         nir_loop *loop = nir_cf_node_as_loop(block->cf_node.parent);
         if (loop->control == nir_loop_control_none)
            loop->control = nir_loop_control_dont_unroll;
      }
      nir_foreach_instr_safe(instr, then) {
         nir_instr_move(nir_after_block(block), instr);
         if (instr == last)
            break;
      }
      progress = true;
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* Repeated first-word options in separate arithmetic branches can
 * leave common expressions outside ordinary dominance-based CSE.
 * Use global value numbering only in acyclic code without cross-lane
 * effects. Pin all storage reads during scheduling, including loads
 * guarded solely by control flow. Only fixed driver metadata may move.
 * Keeping loops out avoids extending live ranges across backedges. */
static bool
schedule_air_options(nir_shader *nir, unsigned cached)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   /* nir_opt_gcm visits every implementation. */
   nir_foreach_function_impl(fn, nir) {
      if (fn != impl)
         return false;
   }
   nir_intrinsic_instr *pin[32];
   unsigned count = 0;
   uint32_t seen = 0, repeated = 0;
   nir_foreach_block(block, impl) {
      if (nir_block_get_following_loop(block))
         return false;
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_load_const || instr->type == nir_instr_type_alu ||
             instr->type == nir_instr_type_phi || instr->type == nir_instr_type_undef)
            continue;
         if (instr->type != nir_instr_type_intrinsic)
            return false;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         switch (intr->intrinsic) {
         case nir_intrinsic_load_workgroup_id:
         case nir_intrinsic_load_local_invocation_id:
         case nir_intrinsic_bindless_resource_ir3:
            break;
         case nir_intrinsic_store_global_offset:
            if (nir_intrinsic_can_reorder(intr))
               return false;
            break;
         case nir_intrinsic_load_ubo:
            if ((!air_literal(intr->src[0].ssa, PIANO_DIRECT_AIR_STORAGE_UBO) &&
                 !air_literal(intr->src[0].ssa, PIANO_DIRECT_AIR_ROOT_UBO)) ||
                !nir_src_is_const(intr->src[1]) || nir_intrinsic_access(intr))
               return false;
            break;
         case nir_intrinsic_load_ssbo: {
            if (!nir_def_is_intrinsic(intr->src[0].ssa) ||
                nir_intrinsic_access(intr) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER))
               return false;
            nir_intrinsic_instr *desc = nir_def_as_intrinsic(intr->src[0].ssa);
            uint32_t slot;
            if (desc->intrinsic != nir_intrinsic_bindless_resource_ir3 ||
                nir_intrinsic_desc_set(desc) != PIANO_DIRECT_STORAGE_SET ||
                !tile_literal(desc->src[0].ssa, &slot) || slot >= util_bitcount(cached))
               return false;
            if (intr->def.num_components == 1 && intr->def.bit_size == 32 &&
                air_literal(intr->src[1].ssa, 0)) {
               repeated |= seen & (1u << slot);
               seen |= 1u << slot;
            }
            if (count == ARRAY_SIZE(pin))
               return false;
            pin[count++] = intr;
            break;
         }
         default:
            return false;
         }
      }
   }
   if (!repeated)
      return false;
   for (unsigned i = 0; i < count; ++i)
      nir_intrinsic_set_access(pin[i], ACCESS_NON_WRITEABLE);
   bool changed = nir_opt_gcm(nir, true, false);
   for (unsigned i = 0; i < count; ++i)
      nir_intrinsic_set_access(pin[i], ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
   return changed;
}
