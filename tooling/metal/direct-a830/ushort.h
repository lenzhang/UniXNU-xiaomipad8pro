/* SPDX-License-Identifier: MIT */
#pragma once
#include "tile_predicates.h"

static nir_def *
ushort_base(nir_def *def)
{
   uint32_t mask;
   return tile_literal(tile_operand(def, nir_op_iand, 1), &mask) && mask == 0xffff
             ? tile_operand(def, nir_op_iand, 0) : NULL;
}

/* Low 16 bits commute with addition and left shift. Require literal
 * shift counts in the common range of both widths. Preserve every other
 * use of the wide inputs and zero extend before the address is used. */
static bool
lower_ushort_address(nir_builder *b, nir_alu_instr *alu, void *unused)
{
   nir_def *end = ushort_base(&alu->def);
   nir_def *sum = ushort_base(tile_operand(end, nir_op_ishl, 0));
   nir_def *first = ushort_base(tile_operand(sum, nir_op_iadd, 0));
   nir_def *x = tile_operand(first, nir_op_ishl, 0);
   nir_def *y = tile_operand(sum, nir_op_iadd, 1);
   uint32_t a, c;
   if (!x || !y || alu->def.num_components != 1 ||
       !tile_literal(tile_operand(first, nir_op_ishl, 1), &a) || a >= 16 ||
       !tile_literal(tile_operand(end, nir_op_ishl, 1), &c) || c >= 16)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *shifted = nir_ishl_imm(b, nir_u2u16(b, x), a);
   nir_def *value = nir_iadd(b, shifted, nir_u2u16(b, y));
   nir_def_replace(&alu->def, nir_u2u32(b, nir_ishl_imm(b, value, c)));
   return true;
}
