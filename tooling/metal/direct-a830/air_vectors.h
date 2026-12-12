/* SPDX-License-Identifier: MIT */
#pragma once

#include "air_reads.h"

/* AIR frequently emits consecutive words as (base64 + k, 0). Expose
 * the displacement to NIR without moving any checks or memory effects.
 * A small nonnegative byte displacement has the same extension under
 * signed and unsigned addressing. */
static bool
air_global_offset(nir_builder *b, nir_intrinsic_instr *intr, void *unused)
{
   bool store = intr->intrinsic == nir_intrinsic_store_global_offset;
   if ((!store && intr->intrinsic != nir_intrinsic_load_global_offset) ||
       nir_intrinsic_access(intr) || nir_intrinsic_base(intr) || nir_intrinsic_offset_shift(intr) ||
       !air_literal(intr->src[1 + store].ssa, 0))
      return false;
   nir_def *addr = intr->src[store].ssa;
   nir_def *base = tile_operand(addr, nir_op_iadd, 0);
   nir_def *delta = tile_operand(addr, nir_op_iadd, 1);
   if (!base || !delta || !nir_def_is_const(delta))
      return false;
   uint64_t bytes = nir_scalar_as_uint(nir_get_scalar(delta, 0));
   if (!bytes || bytes > 12 || (bytes & 3))
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_src_rewrite(&intr->src[store], base);
   nir_src_rewrite(&intr->src[1 + store], nir_imm_int(b, bytes));
   return true;
}

static bool
join_air_globals(unsigned mul, unsigned offset, unsigned bits, unsigned components, int64_t hole,
                 nir_intrinsic_instr *a, nir_intrinsic_instr *b, void *unused)
{
   return (a->intrinsic == nir_intrinsic_load_global_offset ||
           a->intrinsic == nir_intrinsic_store_global_offset) &&
          a->intrinsic == b->intrinsic && !nir_intrinsic_access(a) && !nir_intrinsic_access(b) &&
          !hole && bits == 32 && components <= 4 && mul >= 4 && !(offset & 3);
}

/* The packet validates each argument length against UINT32_MAX. Once
 * the high half is zero, (length >= w && length - w >= offset) has
 * identical 32-bit semantics for a zero-extended byte offset. */
static bool
narrow_span(nir_builder *b, nir_alu_instr *alu, void *unused)
{
   nir_def *guard = &alu->def;
   nir_def *enough = tile_operand(guard, nir_op_iand, 0);
   nir_def *fits = tile_operand(guard, nir_op_iand, 1);
   nir_def *last = tile_operand(fits, nir_op_uge, 0);
   nir_def *offset = tile_operand(tile_operand(fits, nir_op_uge, 1), nir_op_u2u64, 0);
   nir_def *size = tile_operand(enough, nir_op_uge, 0);
   nir_def *packed = tile_operand(last, nir_op_iadd, 0);
   nir_def *minus = tile_operand(last, nir_op_iadd, 1);
   uint32_t width;
   if (!offset || offset->bit_size != 32 || !size || size->bit_size != 32 ||
       !tile_literal(tile_operand(enough, nir_op_uge, 1), &width) ||
       tile_operand(packed, nir_op_pack_64_2x32_split, 0) != size ||
       !air_literal(tile_operand(packed, nir_op_pack_64_2x32_split, 1), 0) ||
       !minus || !nir_def_is_const(minus) || nir_scalar_as_uint(nir_get_scalar(minus, 0)) != 0ull - width)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def_replace(guard, nir_iand(b, enough, nir_uge(b, nir_iadd_imm(b, size, 0u - width), offset)));
   return true;
}
