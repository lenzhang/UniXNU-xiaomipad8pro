/* SPDX-License-Identifier: MIT */
#pragma once

#include "air_reads.h"
#include "rt/ray_query.h"

/* Match a clipped two-dimensional copy after root and span folding.
 * Width, height and both pairs of strides must be uniform. */
struct copy_row {
   nir_def *dx, *dy, *size, *base;
   unsigned slot;
};

static bool
copy_ubo(nir_def *v, unsigned slot, unsigned byte)
{
   if (!v || !nir_def_is_intrinsic(v) || v->bit_size != 32)
      return false;
   nir_intrinsic_instr *load = nir_def_as_intrinsic(v);
   return load->intrinsic == nir_intrinsic_load_ubo && air_literal(load->src[0].ssa, slot) &&
          air_literal(load->src[1].ssa, byte);
}

static bool
copy_axis(nir_def *v, unsigned axis, unsigned size, nir_def *id)
{
   nir_def *base = tile_operand(v, nir_op_iadd, 0);
   if (!base || v->bit_size != 32 || !air_literal(tile_operand(base, nir_op_ishl, 1), util_logbase2(size)))
      return false;
   nir_alu_src *local = &nir_def_as_alu(v)->src[1];
   nir_alu_src *group = &nir_def_as_alu(base)->src[0];
   return local->src.ssa == id && local->swizzle[0] == axis &&
          nir_def_is_intrinsic(group->src.ssa) && group->swizzle[0] == axis &&
          nir_def_as_intrinsic(group->src.ssa)->intrinsic == nir_intrinsic_load_workgroup_id;
}

static bool
copy_offset(struct copy_row *r, nir_def *off, nir_def *x, nir_def *y)
{
   nir_def *sum = tile_operand(off, nir_op_ishl, 0);
   nir_def *a = tile_operand(sum, nir_op_iadd, 1), *b = tile_operand(sum, nir_op_iadd, 0);
   r->dx = tile_operand(a, nir_op_imul, 0);
   r->dy = tile_operand(b, nir_op_imul, 0);
   return r->dx && r->dy && !r->dx->divergent && !r->dy->divergent &&
          air_literal(tile_operand(off, nir_op_ishl, 1), 2) &&
          tile_operand(a, nir_op_imul, 1) == x && tile_operand(b, nir_op_imul, 1) == y;
}

static bool
copy_source(struct copy_row *r, nir_def *value, nir_def *x, nir_def *y,
            uint32_t cached, nir_intrinsic_instr **read)
{
   nir_def *load = tile_operand(value, nir_op_bcsel, 1);
   nir_def *guard = tile_operand(value, nir_op_bcsel, 0);
   nir_def *off = tile_operand(guard, nir_op_ult, 0);
   nir_def *size = tile_operand(guard, nir_op_ult, 1);
   if (!load || !guard || !nir_def_is_intrinsic(load) || !copy_offset(r, off, x, y))
      return false;
   nir_intrinsic_instr *in = *read = nir_def_as_intrinsic(load);
   if (in->intrinsic != nir_intrinsic_load_ssbo || nir_intrinsic_offset_shift(in) ||
       off->bit_size != 32 ||
       !nir_def_is_intrinsic(in->src[0].ssa) || !list_is_singular(&load->uses) ||
       !list_is_singular(&value->uses) || tile_operand(in->src[1].ssa, nir_op_bcsel, 0) != guard ||
       tile_operand(in->src[1].ssa, nir_op_bcsel, 1) != off ||
       !air_literal(tile_operand(size, nir_op_iand, 1), ~3u))
      return false;
   nir_intrinsic_instr *desc = nir_def_as_intrinsic(in->src[0].ssa);
   uint32_t index;
   if (desc->intrinsic != nir_intrinsic_bindless_resource_ir3 ||
       nir_intrinsic_desc_set(desc) != PIANO_DIRECT_STORAGE_SET ||
       !tile_literal(desc->src[0].ssa, &index) || index >= util_bitcount(cached))
      return false;
   while (index--)
      cached &= cached - 1;
   r->slot = ffs(cached) - 1;
   r->size = size;
   r->base = &desc->def;
   return copy_ubo(tile_operand(size, nir_op_iand, 0), PIANO_DIRECT_AIR_STORAGE_UBO,
                   r->slot * 16 + 8);
}

static bool
copy_destination(struct copy_row *r, nir_def *addr, nir_def *x, nir_def *y, unsigned slot)
{
   nir_def *guard = tile_operand(addr, nir_op_bcsel, 0);
   nir_def *enough = tile_operand(guard, nir_op_iand, 0);
   nir_def *fits = tile_operand(guard, nir_op_iand, 1);
   nir_def *ptr = tile_operand(addr, nir_op_bcsel, 1);
   nir_def *off = tile_operand(fits, nir_op_uge, 1);
   nir_def *last = tile_operand(fits, nir_op_uge, 0);
   nir_def *aligned = tile_operand(tile_operand(ptr, nir_op_iadd, 1), nir_op_u2u64, 0);
   r->size = tile_operand(enough, nir_op_uge, 0);
   r->base = tile_operand(ptr, nir_op_iadd, 0);
   unsigned byte = (PIANO_ROOT_FIRST_SLOT + slot) * PIANO_ROOT_ENTRY_BYTES;
   if (!copy_offset(r, off, x, y) || off->bit_size != 32 ||
       !copy_ubo(r->size, PIANO_DIRECT_AIR_ROOT_UBO, byte + 16) ||
       !air_literal(tile_operand(enough, nir_op_uge, 1), 4) ||
       tile_operand(last, nir_op_iadd, 0) != r->size ||
       !air_literal(tile_operand(last, nir_op_iadd, 1), -4u) ||
       tile_operand(aligned, nir_op_iand, 0) != off ||
       !air_literal(tile_operand(aligned, nir_op_iand, 1), ~3u) ||
       !r->base || !nir_def_is_alu(r->base))
      return false;
   nir_alu_instr *pack = nir_def_as_alu(r->base);
   return pack->op == nir_op_pack_64_2x32_split && pack->src[0].swizzle[0] == 0 &&
          pack->src[1].swizzle[0] == 1 && pack->src[0].src.ssa == pack->src[1].src.ssa &&
          copy_ubo(pack->src[0].src.ssa, PIANO_DIRECT_AIR_ROOT_UBO, byte);
}

/* The original clip guarantees a nonzero height here. Check the last
 * row using two unsigned 16-bit factors so the product fits, then allow
 * the full last row by subtracting its width from the capacity. */
static nir_def *
copy_fits(nir_builder *b, const struct copy_row *r, nir_def *width, nir_def *height)
{
   nir_def *words = nir_ushr_imm(b, r->size, 2);
   nir_def *enough = nir_uge(b, words, width);
   nir_def *last = nir_isub(b, words, width);
   nir_def *y = nir_iadd_imm(b, height, -1);
   nir_def *end = nir_imul(b, r->dy, y);
   nir_def *fits = nir_ult_imm(b, nir_ior(b, r->dy, y), 1u << 16);
   nir_def *row = nir_iand(b, nir_ieq_imm(b, r->dx, 1), nir_uge(b, r->dy, width));
   return nir_iand(b, row, nir_iand(b, fits, nir_iand(b, enough, nir_uge(b, last, end))));
}

static bool
vector_copy(nir_shader *nir, uint32_t cached, uint32_t writes, unsigned wave)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   unsigned width = nir->info.workgroup_size[0], height = nir->info.workgroup_size[1];
   /* The pitch, alignment and span tests run even on scalar fallbacks.
    * Require a full wave of four-word transfers on an unclipped tile. */
   if (width * height < 4 * wave)
      return false;
   if (!cached || util_bitcount(writes) != 1 || width < 4 || height < 4 ||
       (cached & writes) || nir->info.workgroup_size_variable ||
       !util_is_power_of_two_nonzero(width) || !util_is_power_of_two_nonzero(height))
      return false;
   nir_intrinsic_instr *store = NULL, *read = NULL;
   nir_def *id = NULL;
   nir_foreach_block(p, impl) {
      if (nir_block_get_following_loop(p))
         return false;
      nir_foreach_instr(i, p) {
         if (i->type == nir_instr_type_alu || i->type == nir_instr_type_load_const ||
             i->type == nir_instr_type_phi)
            continue;
         if (i->type != nir_instr_type_intrinsic)
            return false;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(i);
         switch (intr->intrinsic) {
         case nir_intrinsic_load_local_invocation_id:
            if (id)
               return false;
            id = &intr->def;
            break;
         case nir_intrinsic_load_workgroup_id:
            break;
         case nir_intrinsic_bindless_resource_ir3:
         case nir_intrinsic_load_ubo:
            if (!nir_src_is_const(intr->src[0]))
               return false;
            break;
         case nir_intrinsic_load_ssbo:
            if (nir_intrinsic_access(intr) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER))
               return false;
            break;
         case nir_intrinsic_store_global_offset:
            if (store || intr->num_components != 1 || intr->src[0].ssa->bit_size != 32 ||
                nir_intrinsic_access(intr) || nir_intrinsic_base(intr) || nir_intrinsic_offset_shift(intr) ||
                !air_literal(intr->src[2].ssa, 0) || nir_intrinsic_write_mask(intr) != 1)
               return false;
            store = intr;
            break;
         default:
            return false;
         }
      }
   }
   if (!id || id->bit_size != 32 || !store || store->instr.block->cf_node.parent->type != nir_cf_node_if)
      return false;
   nir_if *clip = nir_cf_node_as_if(store->instr.block->cf_node.parent);
   if (nir_if_first_then_block(clip) != store->instr.block || clip->cf_node.parent != &impl->cf_node)
      return false;
   nir_def *xt = tile_operand(clip->condition.ssa, nir_op_iand, 1);
   nir_def *yt = tile_operand(clip->condition.ssa, nir_op_iand, 0);
   nir_def *x = tile_operand(xt, nir_op_ult, 0), *y = tile_operand(yt, nir_op_ult, 0);
   nir_def *cols = tile_operand(xt, nir_op_ult, 1), *rows = tile_operand(yt, nir_op_ult, 1);
   if (!cols || !rows || !copy_axis(x, 0, width, id) || !copy_axis(y, 1, height, id))
      return false;
   nir_custom_divergence_analysis(nir, nir_divergence_across_subgroups);
   struct copy_row src, dst;
   nir_def *value = store->src[0].ssa;
   if (cols->divergent || rows->divergent ||
       !copy_source(&src, value, x, y, cached, &read) ||
       !copy_destination(&dst, store->src[1].ssa, x, y, ffs(writes) - 1) ||
       read->instr.block != store->instr.block || nir_def_block(value) != store->instr.block)
      return false;

   nir_builder b = nir_builder_create(impl);
   b.cursor = nir_before_instr(&store->instr);
   /* Only read an address in the root table prefix already used by the store. */
   if (src.slot >= (unsigned)ffs(writes) - 1)
      return false;
   unsigned byte = (PIANO_ROOT_FIRST_SLOT + src.slot) * PIANO_ROOT_ENTRY_BYTES;
   nir_def *lo = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, PIANO_DIRECT_AIR_ROOT_UBO),
                              nir_imm_int(&b, byte), .align_mul = 4, .range_base = byte, .range = 4);
   nir_def *addr = nir_ior(&b, lo, nir_u2u32(&b, dst.base));
   nir_def *pitch = nir_ior(&b, src.dy, dst.dy);
   nir_def *fast = nir_ieq_imm(&b, nir_iand_imm(&b, cols, width - 1), 0);
   fast = nir_iand(&b, fast, nir_ieq_imm(&b, nir_iand_imm(&b, pitch, 3), 0));
   fast = nir_iand(&b, fast, nir_ieq_imm(&b, nir_iand_imm(&b, addr, 15), 0));
   fast = nir_iand(&b, fast, copy_fits(&b, &src, cols, rows));
   fast = nir_iand(&b, fast, copy_fits(&b, &dst, cols, rows));
   /* The clip is the only enclosing condition. Whole X groups are
    * active, and each participating lane covers four adjacent columns
    * at a local row >= its original row. Thus the clip cannot discard
    * a needed lane, including a partially occupied last Y group.
    * Linear dispatch keeps the work in the first quarter of waves. */
   nir_if *wide = nir_push_if(&b, fast);
   nir_def *lane = nir_channel(&b, id, 0), *line = nir_channel(&b, id, 1);
   nir_def *vx = nir_iadd(&b, tile_operand(x, nir_op_iadd, 0),
                          nir_iand_imm(&b, nir_ishl_imm(&b, lane, 2), width - 1));
   nir_def *dy = nir_ior(&b, nir_ishl_imm(&b, line, 2),
                         nir_ushr_imm(&b, lane, util_logbase2(width) - 2));
   nir_def *vy = nir_iadd(&b, tile_operand(y, nir_op_iadd, 0), dy);
   nir_push_if(&b, nir_iand(&b, nir_ult_imm(&b, line, height / 4), nir_ult(&b, vy, rows)));
   nir_def *src_byte = nir_ishl_imm(&b, nir_iadd(&b, nir_imul(&b, src.dy, vy), vx), 2);
   nir_def *dst_byte = nir_ishl_imm(&b, nir_iadd(&b, nir_imul(&b, dst.dy, vy), vx), 2);
   nir_def *words = nir_load_ssbo(&b, 4, 32, src.base, src_byte, .align_mul = 16,
                                  .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
   nir_store_global(&b, words, nir_iadd(&b, dst.base, nir_u2u64(&b, dst_byte)), .align_mul = 16);
   nir_pop_if(&b, NULL);
   nir_push_else(&b, wide);
   nir_instr_move(b.cursor, &read->instr);
   nir_instr_move(nir_after_instr(&read->instr), nir_def_instr(value));
   nir_instr_move(nir_after_instr(nir_def_instr(value)), &store->instr);
   nir_pop_if(&b, wide);

   /* Sink the original address chains, including intermediate values
    * with several uses, into the scalar fallback in dependency order. */
   nir_block *before = nir_cf_node_as_block(nir_cf_node_prev(&wide->cf_node));
   nir_block *fallback = store->instr.block;
   nir_foreach_instr_reverse_safe(instr, before) {
      if (instr->type != nir_instr_type_alu)
         continue;
      bool local = true;
      nir_foreach_use_including_if(use, &nir_instr_as_alu(instr)->def) {
         if (nir_src_is_if(use) || nir_src_use_instr(use)->block != fallback) {
            local = false;
            break;
         }
      }
      if (local)
         nir_instr_move(nir_before_block(fallback), instr);
   }
   return nir_progress(true, impl, nir_metadata_none);
}
