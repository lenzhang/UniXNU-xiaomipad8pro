/* SPDX-License-Identifier: MIT */
#pragma once

#include "compiler.h"
#include "air_reads.h"
#include "rt/ray_query.h"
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

/* Static AIR root loads have already become driver UBO reads. Match a
 * whole, unswizzled 64-bit field of exactly this table. */
static bool
extent_root_field(nir_def *def, uint32_t *byte)
{
   if (!def || !nir_def_is_alu(def) || def->num_components != 1 || def->bit_size != 64)
      return false;
   nir_alu_instr *pack = nir_def_as_alu(def);
   if (pack->op != nir_op_pack_64_2x32 || pack->src[0].swizzle[0] != 0 ||
       pack->src[0].swizzle[1] != 1)
      return false;
   nir_def *words = pack->src[0].src.ssa;
   if (!nir_def_is_intrinsic(words) || words->num_components != 2 || words->bit_size != 32)
      return false;
   nir_intrinsic_instr *load = nir_def_as_intrinsic(words);
   return load->intrinsic == nir_intrinsic_load_ubo &&
          air_literal(load->src[0].ssa, PIANO_DIRECT_AIR_ROOT_UBO) &&
          tile_literal(load->src[1].ssa, byte);
}

/* Recognize the translator's checked scalar dword store:
 *   (ok ? root[slot].base + (off & ~3) : sink) + (((ok ? off & 3 : 0) >> 2) << 2)
 * The second displacement is zero. The first rounds down a zero-extended
 * unsigned byte offset, so its unrounded upper bound covers the store.
 * Ordinary buffer root entries have zero in the fourth field (pack_roots).
 * Acceleration structures and dynamic resident-table searches are excluded. */
static bool
extent_root_store(nir_intrinsic_instr *store, unsigned *slot, nir_def **offset)
{
   if (store->src[0].ssa->bit_size != 32 || store->num_components != 1 ||
       nir_intrinsic_base(store) || !air_literal(store->src[2].ssa, 0))
      return false;
   nir_def *addr = store->src[1].ssa;
   nir_def *select = tile_operand(addr, nir_op_iadd, 0);
   nir_def *ptr = tile_operand(select, nir_op_bcsel, 1);
   nir_def *aligned = tile_operand(ptr, nir_op_iadd, 1);
   nir_def *off = tile_operand(aligned, nir_op_iadd, 0);
   nir_def *neg = tile_operand(aligned, nir_op_iadd, 1);
   nir_def *rem = tile_operand(neg, nir_op_ineg, 0);
   nir_def *low = tile_operand(rem, nir_op_pack_64_2x32_split, 0);
   nir_def *word = tile_operand(low, nir_op_iand, 0);
   uint32_t base, kind, sink;
   if (!off || !extent_root_field(tile_operand(ptr, nir_op_iadd, 0), &base) ||
       base % PIANO_ROOT_ENTRY_BYTES || base / PIANO_ROOT_ENTRY_BYTES < PIANO_ROOT_FIRST_SLOT ||
       !extent_root_field(tile_operand(select, nir_op_bcsel, 2), &sink) || sink != PIANO_ROOT_ENTRY_BYTES ||
       !extent_root_field(tile_operand(off, nir_op_iadd, 0), &kind) || kind != base + 24 ||
       tile_operand(word, nir_op_unpack_64_2x32_split_x, 0) != off ||
       !air_literal(tile_operand(low, nir_op_iand, 1), 3) ||
       !air_literal(tile_operand(rem, nir_op_pack_64_2x32_split, 1), 0))
      return false;
   nir_def *delta = tile_operand(addr, nir_op_iadd, 1);
   nir_def *shift = tile_operand(tile_operand(delta, nir_op_ishl, 0), nir_op_u2u64, 0);
   nir_def *part = tile_operand(shift, nir_op_ushr, 0);
   if (!air_literal(tile_operand(shift, nir_op_ushr, 1), 2) ||
       !air_literal(tile_operand(part, nir_op_bcsel, 2), 0) ||
       tile_operand(tile_operand(part, nir_op_bcsel, 1), nir_op_u2u32, 0) != low)
      return false;
   *slot = base / PIANO_ROOT_ENTRY_BYTES - PIANO_ROOT_FIRST_SLOT;
   *offset = tile_operand(tile_operand(off, nir_op_iadd, 1), nir_op_u2u64, 0);
   return *slot < PIANO_DIRECT_BINDINGS && *offset && (*offset)->bit_size == 32;
}

/* Run before SSBO lowering introduces its own global operations. Require
 * complete provenance for all physical accesses. Unknown offsets poison
 * their slot, and an unknown pointer poisons the entire physical proof. */
static uint32_t
bounded_root_stores(nir_shader *nir, struct piano_direct_extent *extent, uint32_t writes)
{
   uint32_t seen = 0;
   nir_foreach_block(block, nir_shader_get_entrypoint(nir)) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         switch (intr->intrinsic) {
         case nir_intrinsic_store_global_offset: {
            unsigned slot;
            nir_def *offset;
            if (!extent_root_store(intr, &slot, &offset) || !(writes & (1u << slot)))
               return 0;
            storage_access(&extent[slot], offset, 0, 4, nir->info.workgroup_size);
            seen |= 1u << slot;
            break;
         }
         case nir_intrinsic_store_global:
         case nir_intrinsic_load_global:
         case nir_intrinsic_load_global_offset:
         case nir_intrinsic_load_global_constant:
         case nir_intrinsic_load_global_constant_offset:
         case nir_intrinsic_global_atomic:
         case nir_intrinsic_global_atomic_swap:
            return 0;
         default:
            break;
         }
      }
   }
   return seen;
}
