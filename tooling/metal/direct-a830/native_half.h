/* SPDX-License-Identifier: MIT */
#pragma once

#include "nir_builder.h"
#include "util/half_float.h"

/* An actual f16 value, widened exactly, or a constant on that lattice.
 * Do not infer precision from a storage width, a mask or fast-math flags. */
static bool
half_operand(nir_scalar *value, bool *integral, bool *negate)
{
   nir_scalar s = *value;
   if (s.def->bit_size != 32)
      return false;
   /* nir_opt_algebraic represents subtraction as addition of a negation. */
   *negate = nir_def_is_alu(s.def) && nir_scalar_alu_op(s) == nir_op_fneg;
   if (*negate) {
      s = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, 0));
      *value = s;
   }
   if (nir_scalar_is_const(s)) {
      float f = nir_scalar_as_float(s);
      if (!isfinite(f) || _mesa_half_to_float(_mesa_float_to_half(f)) != f)
         return false;
      *integral |= truncf(f) == f;
      return true;
   }
   if (!nir_def_is_alu(s.def) || nir_scalar_alu_op(s) != nir_op_f2f32)
      return false;
   *value = nir_scalar_chase_alu_src(s, 0);
   return value->def->bit_size == 16;
}

static nir_def *
half_channel(nir_builder *b, nir_scalar s)
{
   return s.def->bit_size == 16 ? nir_channel(b, s.def, s.comp) :
          nir_imm_float16(b, nir_scalar_as_float(s));
}

/* The product needs at most 22 significant bits and fits binary32's
 * exponent range. For an add/sub with exponent gap <= 12 even the carry
 * fits in 24 bits. Beyond that the small operand is strictly below half
 * a half-ulp, including just below a power of two, even after f32 RNE.
 *
 * Quantize flushes magnitudes below 2^-14 BEFORE rounding. Sums and
 * products by integers are multiples of 2^-24, so rounding them to half
 * cannot cross that threshold. Other products must keep the f32 test. */
static nir_def *
rounded_half_alu(nir_builder *b, nir_scalar result, bool quantize)
{
   if (result.def->bit_size != 32 || !nir_def_is_alu(result.def))
      return NULL;
   nir_op op = nir_scalar_alu_op(result);
   if (op != nir_op_fadd && op != nir_op_fsub && op != nir_op_fmul)
      return NULL;
   nir_scalar x = nir_scalar_chase_movs(nir_scalar_chase_alu_src(result, 0));
   nir_scalar y = nir_scalar_chase_movs(nir_scalar_chase_alu_src(result, 1));
   bool integral = false;
   bool neg_x, neg_y;
   if (!half_operand(&x, &integral, &neg_x) || !half_operand(&y, &integral, &neg_y) ||
       (quantize && op == nir_op_fmul && !integral))
      return NULL;
   nir_def *lhs = half_channel(b, x);
   nir_def *rhs = half_channel(b, y);
   if (neg_x)
      lhs = nir_fneg(b, lhs);
   if (neg_y)
      rhs = nir_fneg(b, rhs);
   nir_def *h = nir_build_alu2(b, op, lhs, rhs);
   if (quantize) {
      nir_def *tiny = nir_ult_imm(b, nir_iand_imm(b, h, 0x7fff), 0x0400);
      h = nir_bcsel(b, tiny, nir_iand_imm(b, h, 0x8000), h);
   }
   return h;
}

/* Lower only the rounding use. Any other consumers still see the
 * original f32 SSA value. AIR half arithmetic already arrives typed
 * when the translator advertises ShaderFloat16 and float controls. */
static bool
lower_native_half(nir_builder *b, nir_alu_instr *alu, void *data)
{
   const unsigned mode = b->shader->info.float_controls_execution_mode;
   bool quantize = alu->op == nir_op_fquantize2f16;
   if (!quantize && alu->op != nir_op_f2f16_rtne &&
       !(alu->op == nir_op_f2f16 && nir_is_rounding_mode_rtne(mode, 16)))
      return false;
   bool native = !nir_is_rounding_mode_rtz(mode, 16) && !nir_is_rounding_mode_rtz(mode, 32) &&
                 !nir_is_denorm_flush_to_zero(mode, 16);
   if (!quantize && (!native || alu->def.num_components != 1))
      return false;

   uint32_t saved = b->fp_math_ctrl;
   b->fp_math_ctrl = nir_fp_no_fast_math;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *channels[NIR_MAX_VEC_COMPONENTS];
   for (unsigned i = 0; i < alu->def.num_components; ++i) {
      nir_scalar src = nir_scalar_chase_movs(nir_scalar_chase_alu_src(nir_get_scalar(&alu->def, i), 0));
      nir_def *h = native ? rounded_half_alu(b, src, quantize) : NULL;
      if (!h) {
         if (!quantize) {
            b->fp_math_ctrl = saved;
            return false;
         }
         nir_def *f = nir_channel(b, src.def, src.comp);
         nir_def *tiny = nir_ult_imm(b, nir_iand_imm(b, f, 0x7fffffff), 0x38800000);
         h = nir_f2f16_rtne(b, nir_bcsel(b, tiny, nir_iand_imm(b, f, 0x80000000u), f));
      }
      channels[i] = quantize ? nir_f2f32(b, h) : h;
   }
   nir_def_replace(&alu->def, nir_vec(b, channels, alu->def.num_components));
   b->fp_math_ctrl = saved;
   return true;
}
