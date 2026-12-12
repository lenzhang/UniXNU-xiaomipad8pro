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
   nir_def *bytes = tile_operand(enough, nir_op_uge, 0);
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
   if (!bytes || !air_literal(tile_operand(enough, nir_op_uge, 1), width) ||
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
   return air_read_guard(word, guard, slot, 4);
}

/* Run before Direct adds its per-access bounds check. Restrict the
 * combine to straight-line, ordinary read-only words with one masked
 * result. The normal lowering still checks the entire vector before
 * issuing any access, including for empty and truncated views. */
static bool
join_air_reads(nir_builder *b, nir_alu_instr *vec, void *data)
{
   if ((vec->op != nir_op_vec4 && vec->op != nir_op_vec2) || vec->def.bit_size != 32)
      return false;
   nir_def *guard = NULL;
   nir_foreach_use_including_if(src, &vec->def) {
      if (nir_src_is_if(src) || nir_src_use_instr(src)->type != nir_instr_type_alu)
         return false;
      nir_alu_instr *sel = nir_instr_as_alu(nir_src_use_instr(src));
      if (guard || sel->op != nir_op_bcsel || src != &sel->src[1].src)
         return false;
      guard = sel->src[0].src.ssa;
   }
   if (!guard || guard->num_components != 1)
      return false;
   unsigned n = vec->def.num_components;
   nir_def *record = NULL, *word = NULL;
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
      if (i) {
         if (!air_literal(tile_operand(idx, nir_op_iadd, 1), i))
            return false;
         idx = tile_operand(idx, nir_op_iadd, 0);
      }
      if (!idx || (word && idx != word))
         return false;
      if (!word && !air_read_guard(idx, guard, slot, 4 * n))
         return false;
      if (record && nir_scalar_as_uint(nir_get_scalar(record, 0)) != slot)
         return false;
      record = load->src[0].ssa;
      word = idx;
   }

   b->cursor = nir_before_instr(&vec->instr);
   nir_def_replace(&vec->def, nir_load_ssbo(b, n, 32, record, word,
                                           .align_mul = 4, .offset_shift = 2));
   return true;
}
