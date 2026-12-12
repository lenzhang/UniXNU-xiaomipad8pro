/* SPDX-License-Identifier: MIT */
#pragma once

#include "compiler/glsl_types.h"
#include "nir_builder.h"
#include "tile_predicates.h"
#include "private_slots.h"
#include "util/u_dynarray.h"

/* A tile address is often computed before testing the active bit. Only
 * refine its range at a use dominated by the test. Combine the guarded
 * loop bound with Mesa's unconditional bounds for the lane and constants.
 * Saturate rather than assuming the address arithmetic can't wrap. */
static uint32_t
active_address_max(nir_shader *nir, struct hash_table *ranges, nir_def *def,
                   nir_def *guard, unsigned depth)
{
   if (!def || def->num_components != 1 || def->bit_size != 32)
      return UINT32_MAX;
   uint32_t max = nir_unsigned_upper_bound(nir, ranges, nir_get_scalar(def, 0));
   if (!depth || nir_def_is_const(def))
      return max;
   nir_def *left = tile_operand(def, nir_op_iadd, 0);
   uint64_t bound;
   if (left) {
      nir_def *right = tile_operand(def, nir_op_iadd, 1);
      bound = (uint64_t)active_address_max(nir, ranges, left, guard, depth - 1) +
              active_address_max(nir, ranges, right, guard, depth - 1);
   } else {
      uint32_t shift;
      if (tile_literal(tile_operand(def, nir_op_ishl, 1), &shift) && shift < 32) {
         nir_def *base = tile_operand(def, nir_op_ishl, 0);
         bound = (uint64_t)active_address_max(nir, ranges, base, guard, depth - 1) << shift;
      } else {
         bound = guarded_tile_max(def, guard, depth);
      }
   }
   return MIN2(max, bound);
}

static bool
prove_active_reads(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_metadata_require(impl, nir_metadata_dominance);
   nir_builder b = nir_builder_create(impl);
   struct hash_table *ranges = _mesa_pointer_hash_table_create(NULL);
   bool progress = false;
   nir_foreach_block(block, impl) {
      if (block->cf_node.parent->type != nir_cf_node_if)
         continue;
      nir_if *branch = nir_cf_node_as_if(block->cf_node.parent);
      if (block != nir_if_first_then_block(branch))
         continue;
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_def *cmp = &nir_instr_as_alu(instr)->def;
         uint32_t limit;
         if (cmp->num_components != 1 ||
             !tile_literal(tile_operand(cmp, nir_op_uge, 0), &limit) ||
             limit >= nir->info.shared_size)
            continue;
         nir_def *offset = tile_operand(cmp, nir_op_uge, 1);
         if (active_address_max(nir, ranges, offset, branch->condition.ssa, 8) > limit)
            continue;
         b.cursor = nir_before_instr(instr);
         nir_def_replace(cmp, nir_imm_true(&b));
         progress = true;
      }
   }
   _mesa_hash_table_destroy(ranges, NULL);
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

static bool
can_join_tile_reads(unsigned align_mul, unsigned align_offset, unsigned bits,
                    unsigned components, int64_t hole, nir_intrinsic_instr *low,
                    nir_intrinsic_instr *high, void *data)
{
   return low->intrinsic == nir_intrinsic_load_shared &&
          high->intrinsic == nir_intrinsic_load_shared &&
          !nir_intrinsic_access(low) && !nir_intrinsic_access(high) &&
          bits == 32 && components <= 4 && !hole &&
          align_mul >= 4 && !(align_offset & 3);
}

/* A bottom-tested, zero-based counter. The AIR ushort form retains the
 * truncation as (i + 1) & 0xffff. Require the exit test on the actual
 * backedge value and no other path into the header. Even an early break
 * elsewhere can only shorten this sequence. */
static nir_def *
tile_counter(nir_loop *loop, uint32_t *count)
{
   if (nir_loop_has_continue_construct(loop))
      return NULL;
   nir_block *latch = nir_loop_last_block(loop);
   nir_cf_node *node = nir_cf_node_prev(&latch->cf_node);
   if (!node || node->type != nir_cf_node_if)
      return NULL;
   nir_if *exit_if = nir_cf_node_as_if(node);
   if (!nir_block_ends_in_break(nir_if_first_then_block(exit_if)))
      return NULL;
   nir_def *cond = exit_if->condition.ssa;
   if (!nir_def_is_alu(cond))
      return NULL;
   nir_alu_instr *cmp = nir_def_as_alu(cond);
   /* A unit step reaches any positive representable limit exactly, so
    * both next == count and next >= count stop at the same iteration. */
   if (cmp->op != nir_op_ieq && cmp->op != nir_op_uge)
      return NULL;
   nir_def *next = cmp->src[0].src.ssa;
   if (next->bit_size != 32 || next->num_components != 1 ||
       nir_src_num_components(cmp->src[1].src) != 1 || !nir_src_is_const(cmp->src[1].src))
      return NULL;
   *count = nir_src_as_uint(cmp->src[1].src);
   if (!*count || !nir_def_is_alu(next))
      return NULL;
   nir_alu_instr *add = nir_def_as_alu(next);
   if (add->op == nir_op_iand) {
      if (nir_src_num_components(add->src[1].src) != 1 || !nir_src_is_const(add->src[1].src))
         return NULL;
      uint32_t mask = nir_src_as_uint(add->src[1].src);
      if ((mask & (mask + 1)) || *count > mask || !nir_def_is_alu(add->src[0].src.ssa))
         return NULL;
      add = nir_def_as_alu(add->src[0].src.ssa);
   }
   if (add->def.num_components != 1 || add->op != nir_op_iadd ||
       nir_src_num_components(add->src[1].src) != 1 ||
       !nir_src_is_const(add->src[1].src) || nir_src_as_uint(add->src[1].src) != 1)
      return NULL;
   nir_def *index = add->src[0].src.ssa;
   if (index->num_components != 1 || nir_def_instr_type(index) != nir_instr_type_phi ||
       nir_def_instr(index)->block != nir_loop_first_block(loop))
      return NULL;
   bool init = false, step = false;
   nir_foreach_phi_src(src, nir_def_as_phi(index)) {
      if (src->pred == latch && src->src.ssa == next)
         step = true;
      else if (src->pred == nir_loop_predecessor_block(loop) && nir_src_is_zero(src->src))
         init = true;
      else
         return NULL;
   }
   return init && step ? index : NULL;
}

static bool
tighten_tile_bounds(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool arrays = false;
   nir_foreach_function_temp_variable(var, impl) {
      if (glsl_type_is_array(var->type) && (glsl_type_is_array(glsl_get_array_element(var->type)) ||
          glsl_get_array_element(var->type) == glsl_uint_type())) {
         arrays = true;
         break;
      }
   }
   if (!arrays && !nir->info.shared_size)
      return false;
   nir_builder b = nir_builder_create(impl);
   struct util_dynarray bounds;
   util_dynarray_init(&bounds, NULL);
   if (arrays)
      bound_active_tiles(&b, &bounds);
   nir_foreach_block(block, impl) {
      nir_loop *loop = nir_block_get_following_loop(block);
      if (!loop)
         continue;
      uint32_t count;
      nir_def *index = tile_counter(loop, &count);
      if (!index)
         continue;
      b.cursor = nir_after_phis(nir_loop_first_block(loop));
      nir_def *bound = nir_umin_imm(&b, index, count - 1);
      nir_def_rewrite_uses_after(index, bound);
      util_dynarray_append(&bounds, bound);
   }
   if (!bounds.size)
      return arrays && compact_private_frames(nir);

   /* Feed the proven ranges to Mesa's existing per-dimension array
    * analysis. Remove these identity operations before code generation. */
   nir_progress(true, impl, nir_metadata_control_flow);
   bool progress = arrays && compact_private_frames(nir);
   progress |= arrays && nir_shrink_vec_array_vars(nir, nir_var_function_temp);
   if (nir->info.shared_size) {
      struct hash_table *ranges = _mesa_pointer_hash_table_create(NULL);
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_alu)
               continue;
            nir_alu_instr *alu = nir_instr_as_alu(instr);
            if (alu->op != nir_op_uge || alu->def.num_components != 1 ||
                alu->src[1].src.ssa->bit_size != 32 || !nir_src_is_const(alu->src[0].src))
               continue;
            nir_scalar cmp = nir_get_scalar(&alu->def, 0);
            uint32_t limit = nir_scalar_as_uint(nir_scalar_chase_alu_src(cmp, 0));
            if (limit >= nir->info.shared_size ||
                nir_unsigned_upper_bound(nir, ranges, nir_scalar_chase_alu_src(cmp, 1)) > limit)
               continue;
            b.cursor = nir_before_instr(instr);
            nir_def_replace(&alu->def, nir_imm_true(&b));
            progress = true;
         }
      }
      _mesa_hash_table_destroy(ranges, NULL);
   }
   util_dynarray_foreach(&bounds, nir_def *, def) {
      nir_alu_instr *bound = nir_def_as_alu(*def);
      nir_instr *constant = nir_def_instr(bound->src[1].src.ssa);
      nir_def_replace(*def, bound->src[0].src.ssa);
      nir_instr_remove(constant);
   }
   util_dynarray_fini(&bounds);
   nir_progress(true, impl, nir_metadata_control_flow);
   return progress;
}

/* For a cooperative tile fill, prove that (local x,y,z,iteration) maps
 * injectively to bytes. Each dimension occupies distinct address bits.
 * Reject carries, truncation, overlapping fields and missing dimensions.
 * Fixed bits distinguish independent tiles of the same shared allocation. */
struct tile_address {
   unsigned dimensions;
   uint32_t fixed, varying;
};

static bool
tile_address_bits(nir_scalar s, nir_def *counter, const unsigned sizes[4],
                  unsigned shift, unsigned depth, struct tile_address *out)
{
   if (!depth || s.def->bit_size != 32 || shift >= 32)
      return false;
   unsigned dim;
   if (s.def == counter)
      dim = 3;
   else if (nir_scalar_is_intrinsic(s) &&
            nir_scalar_intrinsic_op(s) == nir_intrinsic_load_local_invocation_id && s.comp < 3)
      dim = s.comp;
   else if (nir_scalar_is_const(s)) {
      uint32_t value = nir_scalar_as_uint(s);
      if (value > (UINT32_MAX >> shift) || ((value << shift) & (out->fixed | out->varying)))
         return false;
      out->fixed |= value << shift;
      return true;
   } else if (nir_scalar_is_alu(s)) {
      nir_op op = nir_scalar_alu_op(s);
      if (op != nir_op_iadd && op != nir_op_ishl)
         return false;
      nir_scalar a = nir_scalar_chase_alu_src(s, 0), b = nir_scalar_chase_alu_src(s, 1);
      if (op == nir_op_ishl)
         return nir_scalar_is_const(b) && nir_scalar_as_uint(b) < 32 &&
                tile_address_bits(a, counter, sizes, shift + nir_scalar_as_uint(b), depth - 1, out);
      return tile_address_bits(a, counter, sizes, shift, depth - 1, out) &&
             tile_address_bits(b, counter, sizes, shift, depth - 1, out);
   } else {
      return false;
   }

   uint32_t mask = sizes[dim] - 1;
   if ((mask & (mask + 1)) || mask > (UINT32_MAX >> shift) ||
       ((mask << shift) & (out->fixed | out->varying)))
      return false;
   out->dimensions |= 1u << dim;
   out->varying |= mask << shift;
   return true;
}

static bool
tile_barrier(nir_instr *instr)
{
   if (!instr || instr->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   return intr->intrinsic == nir_intrinsic_barrier &&
          nir_intrinsic_execution_scope(intr) == SCOPE_WORKGROUP &&
          nir_intrinsic_memory_scope(intr) == SCOPE_WORKGROUP &&
          nir_intrinsic_memory_modes(intr) == nir_var_mem_shared &&
          nir_intrinsic_memory_semantics(intr) == (NIR_MEMORY_ACQUIRE | NIR_MEMORY_RELEASE);
}

static bool
tile_input(nir_instr *instr)
{
   if (instr->type != nir_instr_type_intrinsic)
      return instr->type == nir_instr_type_alu || instr->type == nir_instr_type_load_const ||
             instr->type == nir_instr_type_phi;
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   switch (intr->intrinsic) {
   case nir_intrinsic_load_workgroup_id:
   case nir_intrinsic_load_local_invocation_id:
   case nir_intrinsic_bindless_resource_ir3:
   case nir_intrinsic_load_ubo:
      return true;
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_load_global:
   case nir_intrinsic_load_global_offset:
      return !(nir_intrinsic_access(intr) & (ACCESS_VOLATILE | ACCESS_COHERENT));
   default:
      return false;
   }
}

/* Once tile_counter has established the exit, require that this is the
 * only branch, with just a break on one side and nothing on the other. */
static bool
straight_tile_loop(nir_loop *loop)
{
   nir_block *body = nir_loop_first_block(loop);
   nir_if *exit_if = nir_block_get_following_if(body);
   if (!exit_if || nir_cf_node_next(&exit_if->cf_node) != &nir_loop_last_block(loop)->cf_node ||
       !exec_list_is_empty(&nir_loop_last_block(loop)->instr_list) ||
       !nir_cf_node_is_last(&nir_if_first_else_block(exit_if)->cf_node) ||
       !exec_list_is_empty(&nir_if_first_else_block(exit_if)->instr_list) ||
       !exec_list_is_singular(&nir_if_first_then_block(exit_if)->instr_list))
      return false;
   return true;
}

/* Only the first, straight-line fill loop can qualify. No earlier shared
 * accesses, communication, writes to other spaces, or intervening reads.
 * All lanes still rendezvous before any consumer can observe the tile. */
static bool
remove_tile_fill_barriers(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_block *entry = nir_start_block(impl);
   nir_loop *loop = nir_block_get_following_loop(entry);
   uint32_t count;
   nir_def *counter = loop ? tile_counter(loop, &count) : NULL;
   if (!counter || nir->info.workgroup_size_variable)
      return false;
   nir_block *after = nir_loop_successor_block(loop);
   if (exec_list_is_empty(&after->instr_list) || !tile_barrier(nir_block_first_instr(after)))
      return false;
   nir_foreach_instr(instr, entry)
      if (!tile_input(instr))
         return false;

   if (!straight_tile_loop(loop))
      return false;
   nir_block *body = nir_loop_first_block(loop);
   const uint16_t *local = nir->info.workgroup_size;
   const unsigned sizes[4] = {local[0], local[1], local[2], count};
   struct tile_address tiles[8];
   unsigned stores = 0;
   bool barriers = false;
   nir_foreach_instr(instr, body) {
      if (tile_input(instr))
         continue;
      if (tile_barrier(instr)) {
         barriers = true;
         continue;
      }
      if (instr->type != nir_instr_type_intrinsic || stores >= ARRAY_SIZE(tiles))
         return false;
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      if (intr->intrinsic != nir_intrinsic_store_shared || nir_intrinsic_access(intr) ||
          nir_intrinsic_base(intr) || nir_src_num_components(intr->src[0]) != 1 ||
          nir_src_bit_size(intr->src[0]) != 32)
         return false;

      struct tile_address addr = {.varying = 3}; /* All four bytes of a dword. */
      if (!tile_address_bits(nir_get_scalar(intr->src[1].ssa, 0), counter, sizes, 0, 10, &addr) ||
          (addr.fixed | addr.varying) >= nir->info.shared_size)
         return false;
      for (unsigned i = 0; i < ARRAY_SIZE(sizes); ++i)
         if (sizes[i] > 1 && !(addr.dimensions & (1u << i)))
            return false;
      for (unsigned i = 0; i < stores; ++i)
         if (!((tiles[i].fixed ^ addr.fixed) & ~(tiles[i].varying | addr.varying)))
            return false;
      tiles[stores++] = addr;
   }
   if (!stores || !barriers)
      return false;
   nir_foreach_instr_safe(instr, body)
      if (tile_barrier(instr))
         nir_instr_remove(instr);
   return nir_progress(true, impl, nir_metadata_control_flow);
}

/* Expose independent shared loads to the scheduler without reassociating
 * a reduction. Prepend seven iterations, feeding each loop-carried value
 * from the preceding copy. The original iteration supplies all live-outs,
 * the only exit comparison, and the original backedge. */
static bool
pipeline_tile_reads(nir_shader *nir, nir_loop *loop)
{
   const unsigned factor = 8;
   uint32_t count;
   if (loop->control == nir_loop_control_dont_unroll || !tile_counter(loop, &count) ||
       count < 32 || count % factor || !straight_tile_loop(loop))
      return false;
   nir_block *body = nir_loop_first_block(loop);
   nir_block *latch = nir_loop_last_block(loop);
   nir_foreach_phi(phi, body) {
      nir_def *next = nir_phi_get_src_from_block(phi, latch)->src.ssa;
      if (nir_def_instr(next)->block != body || nir_def_instr_type(next) == nir_instr_type_phi)
         return false;
   }

   unsigned size = 0, loads = 0;
   nir_instr *first = NULL;
   nir_foreach_instr(instr, body) {
      if (++size > 20)
         return false;
      if (instr->type == nir_instr_type_phi)
         continue;
      if (!first)
         first = instr;
      if (instr->type == nir_instr_type_alu || instr->type == nir_instr_type_load_const)
         continue;
      if (instr->type != nir_instr_type_intrinsic)
         return false;
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      if (intr->intrinsic != nir_intrinsic_load_shared || nir_intrinsic_access(intr) ||
          intr->def.bit_size != 32 || intr->def.num_components != 1)
         return false;
      ++loads;
   }
   if (loads != 2)
      return false;

   struct hash_table *map = _mesa_pointer_hash_table_create(NULL);
   for (unsigned i = 1; i < factor; ++i) {
      for (nir_instr *instr = first; instr; instr = nir_instr_next(instr))
         nir_instr_insert_before(first, nir_instr_clone_deep(nir, instr, map));
      nir_foreach_phi(phi, body) {
         nir_def *next = nir_phi_get_src_from_block(phi, latch)->src.ssa;
         nir_def *copy = _mesa_hash_table_search(map, next)->data;
         _mesa_hash_table_insert(map, &phi->def, copy);
      }
   }
   nir_foreach_phi(phi, body) {
      nir_def *copy = _mesa_hash_table_search(map, &phi->def)->data;
      nir_def_rewrite_uses_after_instr(&phi->def, copy, nir_instr_prev(first));
   }
   _mesa_hash_table_destroy(map, NULL);
   return nir_progress(true, body->impl, nir_metadata_control_flow);
}
