/* SPDX-License-Identifier: MIT */
#pragma once

#include "tile_predicates.h"

/* The phis whose bit 0 is being shown zero. */
struct tile_phis {
   const nir_def *open[4];
   unsigned count;
};

/* Bit 0 of `def` is zero. A phi is taken to be even while its sources are looked at: a value that
 * reaches itself round a loop is even when every way into the loop and every step is. */
static bool
tile_even(nir_def *def, struct tile_phis *phis, unsigned depth)
{
   uint32_t value;
   if (!def || def->num_components != 1 || def->bit_size != 32 || !depth)
      return false;
   if (tile_literal(def, &value))
      return !(value & 1);
   --depth;
   if (nir_def_instr_type(def) == nir_instr_type_phi) {
      for (unsigned i = 0; i < phis->count; ++i)
         if (phis->open[i] == def)
            return true;
      if (phis->count == ARRAY_SIZE(phis->open))
         return false;
      phis->open[phis->count++] = def;
      nir_foreach_phi_src(src, nir_def_as_phi(def))
         if (!tile_even(src->src.ssa, phis, depth))
            return false;
      /* Stays open: what was shown rests only on phis that are all shown, or the answer is no. */
      return true;
   }
   if (!nir_def_is_alu(def))
      return false;
   const nir_op op = nir_def_as_alu(def)->op;
   nir_def *src[3] = {0};
   for (unsigned i = 0; i < MIN2(nir_op_infos[op].num_inputs, ARRAY_SIZE(src)); ++i)
      src[i] = tile_operand(def, op, i);
   switch (op) {
   case nir_op_ishl:
      return (tile_literal(src[1], &value) && (value & 31)) || tile_even(src[0], phis, depth);
   case nir_op_iand:
   case nir_op_imul:
      /* One even factor is enough. Only a literal one is looked for, so that a phi a failed try
       * left open is never taken for shown. */
      return (tile_literal(src[0], &value) && !(value & 1)) || (tile_literal(src[1], &value) && !(value & 1));
   case nir_op_iadd:
   case nir_op_ior:
      return tile_even(src[0], phis, depth) && tile_even(src[1], phis, depth);
   case nir_op_bcsel:
      return tile_even(src[1], phis, depth) && tile_even(src[2], phis, depth);
   default:
      return false;
   }
}

static bool
tile_even_byte(nir_def *def)
{
   struct tile_phis phis = {0};
   return tile_even(def, &phis, 16);
}

/* `shift` places a field of `width` bits at a multiple of its size, whatever the thread's values are. */
static bool
tile_field_shift(nir_def *shift, unsigned width)
{
   uint32_t value;
   for (unsigned i = 0; i < 2; ++i)
      if (tile_literal(tile_operand(shift, nir_op_iand, i), &value)) {
         nir_def *x = tile_operand(shift, nir_op_iand, !i);
         uint32_t by;
         return !(value & ~(32 - width)) ||
                (value == 24 && tile_literal(tile_operand(x, nir_op_ishl, 1), &by) && by == 3 &&
                 tile_even_byte(tile_operand(x, nir_op_ishl, 0)));
      }
   if (!tile_literal(tile_operand(shift, nir_op_ishl, 1), &value))
      return false;
   nir_def *byte = tile_operand(shift, nir_op_ishl, 0);
   if (value != 3) {
      /* (y & 1) << 4: the bits of a place counted in halves. */
      const unsigned by = value & 31;
      for (unsigned i = 0; i < 2; ++i)
         if (tile_literal(tile_operand(byte, nir_op_iand, i), &value))
            return !((uint64_t)value << by & ~(uint64_t)(32 - width));
      return false;
   }
   for (unsigned i = 0; i < 2; ++i)
      if (tile_literal(tile_operand(byte, nir_op_iand, i), &value))
         return !(value & ~(4 - width / 8)) || (value == 3 && tile_even_byte(tile_operand(byte, nir_op_iand, !i)));
   return false;
}

/* The low `width` bits of `def`, which has no others; null where that does not show. */
static nir_def *
tile_field_value(nir_builder *b, nir_def *def, unsigned width, struct hash_table *ranges)
{
   nir_def *x = tile_operand(def, nir_op_u2u32, 0);
   if (x && x->bit_size == width)
      return x;
   if (!def || nir_unsigned_upper_bound(b->shader, ranges, nir_get_scalar(def, 0)) > BITFIELD_MASK(width))
      return NULL;
   return nir_u2uN(b, def, width);
}

/* The word `bits` cuts the bits of `field` from, or `bits` where it cuts fewer; null where it may have others. */
static nir_def *
tile_masked_word(nir_def *bits, uint32_t field)
{
   uint32_t cut;
   for (unsigned i = 0; i < 2; ++i)
      if (tile_literal(tile_operand(bits, nir_op_iand, i), &cut) && !(cut & ~field))
         return cut == field ? tile_operand(bits, nir_op_iand, !i) : bits;
   return NULL;
}

/* AIR stores a half or a byte to threadgroup memory as two atomics on its word: and with
 * ~(mask << s) | bits, then or with bits, bits = value << s. Local memory takes stores of 16 and 8
 * bits, which leave the word's other bytes to whoever writes them. */
static bool
store_tile_field(nir_builder *b, nir_intrinsic_instr *set, void *ranges)
{
   if (set->intrinsic != nir_intrinsic_shared_atomic || !nir_def_is_unused(&set->def) ||
       nir_intrinsic_atomic_op(set) != nir_atomic_op_ior || set->def.bit_size != 32)
      return false;
   nir_instr *last = nir_instr_prev(&set->instr);
   while (last && last->type != nir_instr_type_intrinsic) {
      if (last->type != nir_instr_type_alu && last->type != nir_instr_type_load_const)
         return false;
      last = nir_instr_prev(last);
   }
   if (!last)
      return false;
   nir_intrinsic_instr *clear = nir_instr_as_intrinsic(last);
   if (clear->intrinsic != nir_intrinsic_shared_atomic || !nir_def_is_unused(&clear->def) ||
       nir_intrinsic_atomic_op(clear) != nir_atomic_op_iand || set->src[0].ssa != clear->src[0].ssa ||
       nir_intrinsic_base(set) != nir_intrinsic_base(clear))
      return false;

   nir_def *bits = set->src[1].ssa, *mask = clear->src[1].ssa, *keep = NULL, *shift = NULL, *value;
   uint32_t v, k, by;
   /* The mask keeps the word but for the field. Zero bits have folded out of it; other literal ones
    * have folded in, and the field no longer shows. */
   if (tile_literal(bits, &v)) {
      if (v)
         return false;
      keep = mask;
   } else {
      for (unsigned i = 0; i < 2; ++i)
         if (tile_operand(mask, nir_op_ior, i) == bits)
            keep = tile_operand(mask, nir_op_ior, !i);
   }
   if (!keep)
      return false;
   b->cursor = nir_before_instr(&set->instr);
   unsigned width, start = 0;
   if (tile_literal(keep, &k)) {
      if (k == UINT32_MAX)
         return false;
      start = ffs(~k) - 1;
      width = util_bitcount(~k);
      if ((width != 8 && width != 16) || start % width || ~k != BITFIELD_RANGE(start, width))
         return false;
      nir_def *whole = tile_masked_word(bits, ~k);
      if (tile_literal(bits, &v))
         value = nir_imm_intN_t(b, 0, width);
      else if (whole) /* a field another word has at the same place, as a bfloat is a float's upper half */
         value = nir_u2uN(b, nir_ushr_imm(b, whole, start), width);
      else if (!start)
         value = tile_field_value(b, bits, width, ranges);
      else if (tile_literal(tile_operand(bits, nir_op_iand, 1), &v) && v == ~k)
         /* What was shifted down to be shifted up: a bfloat is the high half of its float. */
         value = nir_u2uN(b, nir_ushr_imm(b, tile_operand(bits, nir_op_iand, 0), start), width);
      else if (!tile_literal(tile_operand(bits, nir_op_ishl, 1), &by) || by != start)
         return false;
      else if (start + width == 32) /* the shift drops every bit above the field */
         value = nir_u2uN(b, tile_operand(bits, nir_op_ishl, 0), width);
      else
         value = tile_field_value(b, tile_operand(bits, nir_op_ishl, 0), width, ranges);
   } else {
      nir_def *field = tile_operand(keep, nir_op_inot, 0);
      shift = tile_operand(field, nir_op_ishl, 1);
      if (!tile_literal(tile_operand(field, nir_op_ishl, 0), &k) || (k != UINT8_MAX && k != UINT16_MAX))
         return false;
      width = k == UINT8_MAX ? 8 : 16;
      if (!tile_field_shift(shift, width))
         return false;
      if (tile_literal(bits, &v))
         value = nir_imm_intN_t(b, 0, width);
      else if (tile_operand(bits, nir_op_ishl, 1) == shift)
         value = tile_field_value(b, tile_operand(bits, nir_op_ishl, 0), width, ranges);
      else
         return false;
   }
   if (!value)
      return false;
   nir_def *offset = shift ? nir_ushr_imm(b, shift, 3) : nir_imm_int(b, start / 8);
   nir_store_shared(b, value, nir_iadd(b, clear->src[0].ssa, offset), .base = nir_intrinsic_base(clear),
                    .align_mul = width / 8);
   nir_instr_remove(&clear->instr);
   nir_instr_remove(&set->instr);
   return true;
}
