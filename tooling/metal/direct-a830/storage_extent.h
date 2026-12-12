/* SPDX-License-Identifier: MIT */
#pragma once

#include "compiler.h"
#include "nir_builder.h"

/* Componentwise upper bound in the nonnegative variables groups[i]-1.
 * Keep the entire prefix, including padding and holes between strides.
 * An unsupported node invalidates the slot, even on a conditional path. */
static void
extent_union(struct piano_direct_extent *a, const struct piano_direct_extent *b)
{
   a->end = MAX2(a->end, b->end);
   for (unsigned i = 0; i < 3; ++i)
      a->stride[i] = MAX2(a->stride[i], b->stride[i]);
}

static bool
extent_scale(struct piano_direct_extent *a, uint32_t scale, uint32_t width)
{
   if (__builtin_mul_overflow(a->end, scale, &a->end) ||
       __builtin_add_overflow(a->end, width, &a->end))
      return false;
   for (unsigned i = 0; i < 3; ++i)
      if (__builtin_mul_overflow(a->stride[i], scale, &a->stride[i]))
         return false;
   return true;
}

static bool
storage_offset(nir_scalar s, const uint16_t local[3], unsigned *budget,
               struct piano_direct_extent *out)
{
   if (!*budget)
      return false;
   --*budget;
   s = nir_scalar_chase_movs(s);
   if (s.def->bit_size != 32)
      return false;
   *out = (struct piano_direct_extent){0};
   if (nir_scalar_is_const(s)) {
      out->end = nir_scalar_as_uint(s);
      return out->end <= INT32_MAX;
   }
   if (nir_scalar_is_intrinsic(s) && s.comp < 3) {
      switch (nir_scalar_intrinsic_op(s)) {
      case nir_intrinsic_load_base_workgroup_id:
      case nir_intrinsic_load_base_global_invocation_id:
         /* Both are lowered to zero by Direct's compute sysval options.
          * A regional AIR offset is a separate UBO load and fails closed. */
         return true;
      case nir_intrinsic_load_workgroup_id:
         out->stride[s.comp] = 1;
         return true;
      case nir_intrinsic_load_num_workgroups:
         out->stride[s.comp] = out->end = 1;
         return true;
      case nir_intrinsic_load_global_invocation_id:
         out->stride[s.comp] = local[s.comp];
         FALLTHROUGH;
      case nir_intrinsic_load_local_invocation_id:
         out->end = local[s.comp] - 1;
         return true;
      case nir_intrinsic_load_local_invocation_index:
         out->end = (uint32_t)local[0] * local[1] * local[2] - 1;
         return true;
      default:
         return false;
      }
   }
   if (!nir_scalar_is_alu(s))
      return false;
   nir_op op = nir_scalar_alu_op(s);
   if (op != nir_op_iadd && op != nir_op_imul && op != nir_op_ishl &&
       op != nir_op_ushr && op != nir_op_bcsel && op != nir_op_umax)
      return false;
   nir_scalar x = nir_scalar_chase_alu_src(s, op == nir_op_bcsel ? 1 : 0);
   nir_scalar y = nir_scalar_chase_alu_src(s, op == nir_op_bcsel ? 2 : 1);
   if (op == nir_op_imul && nir_scalar_is_const(x)) {
      nir_scalar tmp = x;
      x = y;
      y = tmp;
   }
   if (!storage_offset(x, local, budget, out))
      return false;
   if (op == nir_op_imul || op == nir_op_ishl || op == nir_op_ushr) {
      if (!nir_scalar_is_const(y))
         return false;
      uint64_t n = nir_scalar_as_uint(y);
      if (n > INT32_MAX || (op != nir_op_imul && n >= 32))
         return false;
      if (op == nir_op_ushr) {
         /* Round each nonnegative coefficient up. In particular do
          * not truncate the per-group contribution of subword reads. */
         out->end >>= n;
         for (unsigned i = 0; i < 3; ++i)
            out->stride[i] = ((uint64_t)out->stride[i] + (1u << n) - 1) >> n;
         return true;
      }
      return extent_scale(out, op == nir_op_ishl ? 1u << n : (uint32_t)n, 0);
   }
   struct piano_direct_extent rhs;
   if (!storage_offset(y, local, budget, &rhs))
      return false;
   if (op != nir_op_iadd) {
      extent_union(out, &rhs);
      return true;
   }
   for (unsigned i = 0; i < 3; ++i)
      if (__builtin_add_overflow(out->stride[i], rhs.stride[i], &out->stride[i]))
         return false;
   return !__builtin_add_overflow(out->end, rhs.end, &out->end);
}

/* Inspect the final SSBO operations, after read combining but before
 * conversion to ISAM or global pointers destroys descriptor provenance.
 * Include all components, even for a partially masked vector store. */
static void
storage_access(struct piano_direct_extent *extent, nir_def *offset, unsigned shift,
               unsigned width, const uint16_t local[3])
{
   struct piano_direct_extent bound;
   unsigned budget = 64;
   if (shift >= 32 || !storage_offset(nir_get_scalar(offset, 0), local, &budget, &bound) ||
       !extent_scale(&bound, 1u << shift, width))
      extent->end = UINT32_MAX;
   else
      extent_union(extent, &bound);
}
