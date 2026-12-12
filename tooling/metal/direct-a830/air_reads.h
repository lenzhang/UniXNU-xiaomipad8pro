/* SPDX-License-Identifier: MIT */
#pragma once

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
   unsigned n = intr->def.num_components;
   if (intr->intrinsic != nir_intrinsic_load_ssbo || nir_intrinsic_access(intr) ||
       intr->def.bit_size != 32 || n < 2 || n > 4 || nir_intrinsic_offset_shift(intr) != 2 ||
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
