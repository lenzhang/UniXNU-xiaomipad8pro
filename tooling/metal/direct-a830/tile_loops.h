/* SPDX-License-Identifier: MIT */
#pragma once

#include "compiler/glsl_types.h"
#include "nir_builder.h"
#include "tile_predicates.h"
#include "private_slots.h"
#include "util/u_dynarray.h"
#include "util/u_math.h"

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

/* ---- Workgroup-wide cooperative tile fill ----
 *
 * A Metal SIMD group copies an R x W tile into shared memory, each of its
 * lanes taking the columns from its rank in the group, and the other SIMD
 * groups wait at the threadgroup barrier. The rank and stride come from the
 * group's collectives, so a translator cannot see that the lanes cover the
 * columns exactly once. Evaluate the collectives for every invocation of
 * the fixed one-dimensional workgroup instead: with the entering lanes
 * known, a ballot and a clustered sum of a constant have exact values. */

struct coop_lanes {
   uint32_t words[4]; /* bit x: invocation x enters the region */
};

static bool
coop_ballot_bits(const struct coop_lanes *lanes, unsigned wave, unsigned x,
                 unsigned first, unsigned count, uint64_t *bits)
{
   if (!lanes || wave > 64 || x >= 128 || first + count > wave)
      return false;
   const unsigned base = x / wave * wave + first;
   uint64_t word = 0;
   for (unsigned i = 0; i < count; ++i)
      word |= (uint64_t)((lanes->words[(base + i) / 32] >> ((base + i) % 32)) & 1) << i;
   *bits = word;
   return true;
}

static bool
coop_value(nir_scalar s, unsigned x, unsigned wave, const struct coop_lanes *lanes,
           unsigned *budget, uint64_t *out)
{
   if (!*budget || (s.def->bit_size != 32 && s.def->bit_size != 64 && s.def->bit_size != 1))
      return false;
   --*budget;
   if (nir_scalar_is_const(s)) {
      *out = nir_scalar_as_uint(s);
      return true;
   }
   if (nir_scalar_is_intrinsic(s)) {
      nir_intrinsic_instr *intr = nir_def_as_intrinsic(s.def);
      switch (intr->intrinsic) {
      case nir_intrinsic_load_local_invocation_id:
         *out = s.comp ? 0 : x;
         return true;
      case nir_intrinsic_load_local_invocation_index:
         *out = x;
         return true;
      case nir_intrinsic_load_subgroup_id:
         *out = x / wave;
         return true;
      case nir_intrinsic_load_subgroup_size:
         *out = wave;
         return true;
      case nir_intrinsic_load_subgroup_invocation:
         *out = x % wave;
         return true;
      case nir_intrinsic_ballot: {
         /* Word s.comp of the calling invocation's subgroup ballot. */
         uint64_t bits;
         if (s.comp >= 4 || !coop_ballot_bits(lanes, wave, x, 0, wave, &bits))
            return false;
         /* A subgroup ballot spans at most 64 bits: words 2 and 3 are zero. */
         *out = s.comp < 2 ? (bits >> (32 * s.comp)) & 0xffffffffu : 0;
         return true;
      }
      case nir_intrinsic_reduce: {
         /* A clustered sum of a constant over the lanes that enter. */
         if (nir_intrinsic_reduction_op(intr) != nir_op_iadd ||
             nir_intrinsic_cluster_size(intr) != 32 || !nir_src_is_const(intr->src[0]))
            return false;
         uint64_t live;
         if (!coop_ballot_bits(lanes, wave, x, (x % wave) / 32 * 32, 32, &live))
            return false;
         *out = nir_src_as_uint(intr->src[0]) * __builtin_popcountll(live);
         return true;
      }
      default:
         return false;
      }
   }
   if (!nir_scalar_is_alu(s))
      return false;
   nir_op op = nir_scalar_alu_op(s);
   uint64_t v[3] = {0};
   for (unsigned i = 0; i < nir_op_infos[op].num_inputs; ++i)
      if (!coop_value(nir_scalar_chase_alu_src(s, i), x, wave, lanes, budget, &v[i]))
         return false;
   const unsigned bits = s.def->bit_size == 64 ? 64 : 32;
   const uint64_t mask = bits == 64 ? ~0ull : 0xffffffffu, sign = 1ull << (bits - 1);
   int64_t a = (v[0] ^ sign) - sign, b = (v[1] ^ sign) - sign;
   switch (op) {
   case nir_op_iadd: *out = (v[0] + v[1]) & mask; break;
   case nir_op_imul: *out = (v[0] * v[1]) & mask; break;
   case nir_op_ishl: *out = (v[0] << (v[1] & (bits - 1))) & mask; break;
   case nir_op_ushr: *out = v[0] >> (v[1] & (bits - 1)); break;
   case nir_op_iand: *out = v[0] & v[1]; break;
   case nir_op_ior: *out = v[0] | v[1]; break;
   case nir_op_ixor: *out = v[0] ^ v[1]; break;
   case nir_op_inot: *out = !v[0]; break;
   case nir_op_mov: *out = v[0]; break;
   case nir_op_ine: *out = v[0] != v[1]; break;
   case nir_op_ieq: *out = v[0] == v[1]; break;
   case nir_op_ult: *out = v[0] < v[1]; break;
   case nir_op_uge: *out = v[0] >= v[1]; break;
   case nir_op_ilt: *out = a < b; break;
   case nir_op_ige: *out = a >= b; break;
   case nir_op_bcsel: *out = v[0] ? v[1] : v[2]; break;
   case nir_op_u2u64: case nir_op_u2u32: *out = v[0] & 0xffffffffu; break;
   case nir_op_u2u1: *out = v[0] != 0; break;
   case nir_op_b2i32: case nir_op_b2i64: *out = v[0] ? 1 : 0; break;
   default:
      return false;
   }
   return true;
}

/* Whether a value can differ between the invocations of a workgroup. A
 * load through uniform addresses is uniform; the fill reads only buffers
 * its shader never writes. A cycle is uniform unless a lane-dependent
 * leaf sits in it. */
enum { COOP_VISITING, COOP_UNIFORM, COOP_LANE };

static bool
coop_lane_dependent(nir_def *def, struct hash_table *states)
{
   struct hash_entry *entry = _mesa_hash_table_search(states, def);
   if (entry)
      return entry->data == (void *)(uintptr_t)COOP_LANE;
   _mesa_hash_table_insert(states, def, (void *)(uintptr_t)COOP_VISITING);
   bool dependent = false;
   nir_instr *instr = nir_def_instr(def);
   switch (instr->type) {
   case nir_instr_type_load_const:
      break;
   case nir_instr_type_alu: {
      nir_alu_instr *alu = nir_instr_as_alu(instr);
      for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs && !dependent; ++i)
         dependent = coop_lane_dependent(alu->src[i].src.ssa, states);
      break;
   }
   case nir_instr_type_phi:
      nir_foreach_phi_src(src, nir_instr_as_phi(instr))
         dependent |= coop_lane_dependent(src->src.ssa, states);
      break;
   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      switch (intr->intrinsic) {
      case nir_intrinsic_load_ubo:
      case nir_intrinsic_get_ssbo_size:
      case nir_intrinsic_bindless_resource_ir3:
      case nir_intrinsic_load_ssbo:
      case nir_intrinsic_load_global:
      case nir_intrinsic_load_global_offset:
      case nir_intrinsic_load_global_constant:
      case nir_intrinsic_load_workgroup_id:
      case nir_intrinsic_load_num_workgroups:
      case nir_intrinsic_load_subgroup_size:
      case nir_intrinsic_load_num_subgroups:
         for (unsigned i = 0; i < nir_intrinsic_infos[intr->intrinsic].num_srcs && !dependent; ++i)
            dependent = coop_lane_dependent(intr->src[i].ssa, states);
         break;
      default:
         dependent = true;
      }
      break;
   }
   default:
      dependent = true;
   }
   _mesa_hash_table_insert(states, def, (void *)(uintptr_t)(dependent ? COOP_LANE : COOP_UNIFORM));
   return dependent;
}

static bool
coop_subgroup_barrier(nir_instr *instr)
{
   if (instr->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   return intr->intrinsic == nir_intrinsic_barrier &&
          nir_intrinsic_execution_scope(intr) == SCOPE_SUBGROUP &&
          nir_intrinsic_memory_scope(intr) == SCOPE_SUBGROUP;
}

/* A load that no invocation of this shader writes and that may move. */
static bool
coop_read_only(nir_intrinsic_instr *intr)
{
   if (intr->intrinsic == nir_intrinsic_load_global_constant)
      return true;
   if (intr->intrinsic != nir_intrinsic_load_ssbo && intr->intrinsic != nir_intrinsic_load_global)
      return false;
   const enum gl_access_qualifier access = nir_intrinsic_access(intr);
   return (access & ACCESS_NON_WRITEABLE) && (access & ACCESS_CAN_REORDER);
}

struct coop_scan {
   nir_intrinsic_instr *barriers[32];
   nir_intrinsic_instr *store;
   unsigned barrier_count;
};

/* One instruction of the region. Only the fill's column loop may store,
 * and only to shared memory; every subgroup barrier is the translator's
 * ordering of the fill with itself and is recorded for removal. */
static bool
coop_instr(nir_instr *instr, struct coop_scan *scan, bool store_ok)
{
   if (instr->type == nir_instr_type_alu || instr->type == nir_instr_type_load_const ||
       instr->type == nir_instr_type_phi)
      return true;
   /* Jumps are the loops' exits; coop_region counts them. */
   if (instr->type == nir_instr_type_jump)
      return true;
   if (instr->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   if (coop_subgroup_barrier(instr)) {
      if (scan->barrier_count == ARRAY_SIZE(scan->barriers))
         return false;
      scan->barriers[scan->barrier_count++] = intr;
      return true;
   }
   switch (intr->intrinsic) {
   case nir_intrinsic_ballot:
   case nir_intrinsic_reduce:
   case nir_intrinsic_shuffle:
   case nir_intrinsic_shuffle_xor:
   case nir_intrinsic_vote_any:
   case nir_intrinsic_vote_all:
   case nir_intrinsic_vote_ieq:
   case nir_intrinsic_vote_feq:
   case nir_intrinsic_ballot_bitfield_extract:
   case nir_intrinsic_ballot_bit_count_exclusive:
   case nir_intrinsic_ballot_bit_count_inclusive:
   case nir_intrinsic_ballot_bit_count_reduce:
   case nir_intrinsic_read_invocation:
   case nir_intrinsic_load_subgroup_id:
   case nir_intrinsic_load_subgroup_invocation:
   case nir_intrinsic_load_subgroup_size:
   case nir_intrinsic_load_local_invocation_id:
   case nir_intrinsic_load_local_invocation_index:
   case nir_intrinsic_load_workgroup_id:
   case nir_intrinsic_bindless_resource_ir3:
   case nir_intrinsic_load_ubo:
   case nir_intrinsic_get_ssbo_size:
      return true;
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_load_global:
      return coop_read_only(intr);
   case nir_intrinsic_store_shared:
      if (!store_ok || scan->store || nir_intrinsic_access(intr) ||
          nir_src_num_components(intr->src[0]) != 1 || nir_src_bit_size(intr->src[0]) != 32)
         return false;
      scan->store = intr;
      return true;
   default:
      return false;
   }
}

static bool
coop_scan_block(nir_block *block, struct coop_scan *scan, bool store_ok)
{
   nir_foreach_instr(instr, block)
      if (!coop_instr(instr, scan, store_ok))
         return false;
   return true;
}

/* The one counter of a bottom-tested loop: a phi in the header fed with
 * its initial value from before the loop and with next on the back edge. */
static nir_phi_instr *
coop_counter(nir_loop *loop, nir_def **initial, nir_def **next)
{
   if (nir_loop_has_continue_construct(loop))
      return NULL;
   nir_block *header = nir_loop_first_block(loop);
   nir_phi_instr *phi = NULL;
   nir_foreach_instr(instr, header) {
      if (instr->type != nir_instr_type_phi)
         continue;
      if (phi || nir_instr_as_phi(instr)->instr.block != header)
         return NULL;
      phi = nir_instr_as_phi(instr);
   }
   if (!phi || phi->def.num_components != 1 ||
       (phi->def.bit_size != 32 && phi->def.bit_size != 64))
      return NULL;
   *initial = *next = NULL;
   nir_foreach_phi_src(src, phi) {
      if (src->pred == nir_loop_predecessor_block(loop) && !*initial)
         *initial = src->src.ssa;
      else if (src->pred == nir_loop_last_block(loop) && !*next)
         *next = src->src.ssa;
      else
         return NULL;
   }
   if (!*initial || !*next || (*initial)->bit_size != phi->def.bit_size || (*next)->bit_size != phi->def.bit_size)
      return NULL;
   return phi;
}

static bool
coop_literal(nir_def *def, uint64_t *value)
{
   if (!def || def->num_components != 1 || !nir_def_is_const(def))
      return false;
   *value = nir_scalar_as_uint(nir_get_scalar(def, 0));
   return true;
}

/* The other operand of index + delta, in either order. */
static nir_def *
coop_sum_operand(nir_def *def, nir_def *index, unsigned *which)
{
   nir_def *left = tile_operand(def, nir_op_iadd, 0), *right = tile_operand(def, nir_op_iadd, 1);
   if (!left || !right)
      return NULL;
   if (left == index) {
      *which = 1;
      return right;
   }
   if (right == index) {
      *which = 0;
      return left;
   }
   return NULL;
}

/* The loop's one exit, a break taken when the counter (or its next value)
 * reaches a constant. Rows count the trips; columns take the bound. */
static bool
coop_exit(nir_loop *loop, nir_phi_instr *phi, nir_def *next, nir_if **exit, uint64_t *value,
          bool *next_tested)
{
   *exit = NULL;
   foreach_list_typed(nir_cf_node, node, node, &loop->body) {
      if (node->type != nir_cf_node_if)
         continue;
      nir_if *branch = nir_cf_node_as_if(node);
      if (!nir_block_ends_in_break(nir_if_last_then_block(branch)))
         continue;
      if (*exit || !exec_list_is_empty(&nir_if_first_else_block(branch)->instr_list) ||
          !exec_list_is_singular(&nir_if_first_then_block(branch)->instr_list))
         return false;
      *exit = branch;
   }
   if (!*exit)
      return false;
   nir_def *cond = (*exit)->condition.ssa;
   nir_def *index = tile_operand(cond, nir_op_uge, 0), *bound = tile_operand(cond, nir_op_uge, 1);
   *next_tested = false;
   uint64_t limit;
   if (index && bound && (index == &phi->def || index == next) && coop_literal(bound, &limit)) {
      *next_tested = index == next;
   } else if ((index = tile_operand(cond, nir_op_ieq, 0)) && (bound = tile_operand(cond, nir_op_ieq, 1)) &&
              index == next && coop_literal(bound, &limit)) {
      *next_tested = true;
   } else {
      return false;
   }
   /* Rows: trips. Columns: the bound the next value is tested against. */
   *value = *next_tested ? limit : limit + 1;
   return true;
}

struct coop_fill {
   nir_loop *rows, *cols;
   nir_phi_instr *row, *col;
   nir_def *rank, *step;
   nir_if *guard;  /* if (rank < W) around the column loop, or NULL */
   nir_if *row_exit, *col_exit, *bound;
   nir_if *loads[4];  /* branches selecting a loaded value */
   unsigned load_count;
   nir_intrinsic_instr *store;
   uint32_t count, width;
};

/* Leaves of a fill's values and addresses: constants, the two counters
 * and the instructions of the row loop. Anything defined outside it
 * must be uniform across the workgroup. */
static bool
coop_leaves(nir_def *def, const struct coop_fill *fill, struct hash_table *states, unsigned depth)
{
   if (!depth)
      return false;
   if (nir_def_is_const(def) || def == &fill->row->def || def == &fill->col->def)
      return true;
   nir_instr *instr = nir_def_instr(def);
   for (nir_cf_node *node = &instr->block->cf_node; node; node = node->parent) {
      if (node == &fill->rows->cf_node)
         break;
      if (node->type == nir_cf_node_function)
         return !coop_lane_dependent(def, states);
   }
   bool ok = true;
   switch (instr->type) {
   case nir_instr_type_alu: {
      nir_alu_instr *alu = nir_instr_as_alu(instr);
      for (unsigned i = 0; ok && i < nir_op_infos[alu->op].num_inputs; ++i)
         ok = coop_leaves(alu->src[i].src.ssa, fill, states, depth - 1);
      break;
   }
   case nir_instr_type_phi:
      nir_foreach_phi_src(src, nir_instr_as_phi(instr))
         ok &= coop_leaves(src->src.ssa, fill, states, depth - 1);
      break;
   case nir_instr_type_intrinsic: {
      /* A read through its operands; any other intrinsic of the loop
       * must be uniform in the workgroup. */
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      if (!coop_read_only(intr) && intr->intrinsic != nir_intrinsic_load_ubo &&
          intr->intrinsic != nir_intrinsic_bindless_resource_ir3 &&
          intr->intrinsic != nir_intrinsic_get_ssbo_size)
         return !coop_lane_dependent(def, states);
      for (unsigned i = 0; ok && i < nir_intrinsic_infos[intr->intrinsic].num_srcs; ++i)
         ok = coop_leaves(intr->src[i].ssa, fill, states, depth - 1);
      break;
   }
   default:
      return false;
   }
   return ok;
}

/* An address of the fill as a function of (row, column) alone. */
static bool
coop_index(nir_scalar s, const struct coop_fill *fill, uint64_t row, uint64_t col,
           unsigned *budget, uint64_t *out)
{
   if (!*budget || s.def->num_components != 1)
      return false;
   --*budget;
   if (nir_scalar_is_const(s)) {
      *out = nir_scalar_as_uint(s);
      return true;
   }
   if (s.def == &fill->row->def) {
      *out = row;
      return true;
   }
   if (s.def == &fill->col->def) {
      *out = col;
      return true;
   }
   if (!nir_scalar_is_alu(s))
      return false;
   nir_op op = nir_scalar_alu_op(s);
   uint64_t v[2] = {0};
   for (unsigned i = 0; i < nir_op_infos[op].num_inputs; ++i)
      if (!coop_index(nir_scalar_chase_alu_src(s, i), fill, row, col, budget, &v[i]))
         return false;
   const unsigned bits = s.def->bit_size == 64 ? 64 : 32;
   const uint64_t mask = bits == 64 ? ~0ull : 0xffffffffu;
   switch (op) {
   case nir_op_iadd: *out = (v[0] + v[1]) & mask; break;
   case nir_op_imul: *out = (v[0] * v[1]) & mask; break;
   case nir_op_ishl: *out = (v[0] << (v[1] & (bits - 1))) & mask; break;
   case nir_op_ushr: *out = v[0] >> (v[1] & (bits - 1)); break;
   case nir_op_iand: *out = v[0] & v[1]; break;
   case nir_op_ior: *out = v[0] | v[1]; break;
   case nir_op_mov: *out = v[0]; break;
   case nir_op_u2u64: case nir_op_u2u32: *out = v[0] & 0xffffffffu; break;
   default:
      return false;
   }
   return true;
}

static bool
coop_strict(nir_scalar s, const struct coop_fill *fill, unsigned depth)
{
   if (!depth || s.def->num_components != 1)
      return false;
   if (nir_scalar_is_const(s) || s.def == &fill->row->def || s.def == &fill->col->def)
      return true;
   if (!nir_scalar_is_alu(s))
      return false;
   for (unsigned i = 0; i < nir_op_infos[nir_scalar_alu_op(s)].num_inputs; ++i)
      if (!coop_strict(nir_scalar_chase_alu_src(s, i), fill, depth - 1))
         return false;
   return true;
}

static unsigned
coop_jumps(nir_cf_node *node)
{
   unsigned jumps = 0;
   nir_foreach_block_in_cf_node(block, node) {
      nir_instr *last = nir_block_last_instr(block);
      jumps += last && last->type == nir_instr_type_jump;
   }
   return jumps;
}

/* The column loop: a counter from the rank advancing by the stride until
 * its next value reaches the width, one shared store behind a bounds
 * test, and nothing that reads or writes memory otherwise. */
static bool
coop_columns(nir_loop *loop, struct coop_fill *fill, struct coop_scan *scan)
{
   nir_def *next;
   unsigned which;
   uint64_t width;
   bool next_tested;
   fill->cols = loop;
   if (!(fill->col = coop_counter(loop, &fill->rank, &next)) ||
       !coop_exit(loop, fill->col, next, &fill->col_exit, &width, &next_tested) || !next_tested ||
       !width || width > 32 ||
       /* The cover simulation stops at the first column >= width, as uge does */
       nir_def_as_alu(fill->col_exit->condition.ssa)->op != nir_op_uge ||
       (width & (width - 1)) || !(fill->step = coop_sum_operand(next, &fill->col->def, &which)))
      return false;
   fill->width = width;
   scan->store = NULL;
   nir_foreach_block_in_cf_node(block, &loop->cf_node)
      if (!coop_scan_block(block, scan, true))
         return false;
   fill->store = scan->store;
   if (!fill->store || coop_jumps(&loop->cf_node) != 1)
      return false;
   nir_cf_node *parent = fill->store->instr.block->cf_node.parent;
   if (parent->type != nir_cf_node_if)
      return false;
   fill->bound = nir_cf_node_as_if(parent);
   return nir_if_first_then_block(fill->bound) == fill->store->instr.block &&
          exec_list_is_empty(&nir_if_first_else_block(fill->bound)->instr_list);
}

/* The row loop: a counter from zero to a constant, the column loop
 * (behind the rank test when the translator hoisted it), one exit, and
 * no other effect. */
static bool
coop_rows(nir_loop *loop, struct coop_fill *fill, struct coop_scan *scan)
{
   nir_def *initial, *next, *delta;
   unsigned which;
   uint64_t count, value;
   bool next_tested;
   fill->rows = loop;
   fill->guard = NULL;
   fill->cols = NULL;
   if (!(fill->row = coop_counter(loop, &initial, &next)) || !coop_literal(initial, &value) || value ||
       !(delta = coop_sum_operand(next, &fill->row->def, &which)) ||
       !coop_literal(delta, &value) || value != 1 ||
       !coop_exit(loop, fill->row, next, &fill->row_exit, &count, &next_tested) || !count ||
       count > 4096)
      return false;
   fill->count = count;
   if (!coop_scan_block(nir_loop_first_block(loop), scan, false))
      return false;
   foreach_list_typed(nir_cf_node, node, node, &loop->body) {
      if (node->type == nir_cf_node_block) {
         if (!coop_scan_block(nir_cf_node_as_block(node), scan, false))
            return false;
         continue;
      }
      if (node->type == nir_cf_node_loop) {
         if (fill->cols || !coop_columns(nir_cf_node_as_loop(node), fill, scan))
            return false;
         continue;
      }
      if (node->type != nir_cf_node_if)
         return false;
      nir_if *branch = nir_cf_node_as_if(node);
      nir_block *then = nir_if_first_then_block(branch), *other = nir_if_first_else_block(branch);
      if (branch == fill->row_exit) {
         if (!coop_scan_block(then, scan, false) || !coop_scan_block(other, scan, false))
            return false;
         continue;
      }
      /* if (rank < W) { ...; column loop; ... } else {} */
      if (fill->guard || !exec_list_is_singular(&branch->else_list) ||
          !exec_list_is_empty(&other->instr_list) || exec_list_length(&branch->then_list) != 3)
         return false;
      nir_cf_node *body = nir_cf_node_next(&then->cf_node);
      if (!coop_scan_block(then, scan, false) ||
          !coop_scan_block(nir_cf_node_as_block(nir_cf_node_next(body)), scan, false))
         return false;
      fill->guard = branch;
      if (body->type != nir_cf_node_loop ||
          !coop_columns(nir_cf_node_as_loop(body), fill, scan))
         return false;
   }
   return fill->cols && coop_jumps(&loop->cf_node) == 2;
}

static bool
coop_inside(nir_cf_node *node, const nir_if *region)
{
   for (; node; node = node->parent)
      if (node == &region->cf_node)
         return true;
   return false;
}

/* No value of the region escapes it. */
static bool
coop_live_outs(nir_if *region)
{
   nir_foreach_block_in_cf_node(block, &region->cf_node)
      nir_foreach_instr(instr, block) {
         nir_def *def = nir_instr_def(instr);
         if (!def)
            continue;
         nir_foreach_use_including_if(src, def) {
            if (nir_src_is_if(src) ? !coop_inside(&nir_src_use_if(src)->cf_node, region)
                                   : !coop_inside(&nir_src_use_instr(src)->block->cf_node, region))
               return true;
         }
      }
   return false;
}

/* Every branch and loop that decides whether the workgroup reaches the
 * region, and with which values, is the same for all its invocations. */
static bool
coop_uniform_enclosure(nir_cf_node *node, struct hash_table *states)
{
   for (nir_cf_node *child = node, *parent; (parent = child->parent) &&
        parent->type != nir_cf_node_function; child = parent) {
      if (parent->type == nir_cf_node_if) {
         if (coop_lane_dependent(nir_cf_node_as_if(parent)->condition.ssa, states))
            return false;
      } else if (parent->type == nir_cf_node_loop) {
         nir_loop *loop = nir_cf_node_as_loop(parent);
         nir_foreach_instr(instr, nir_loop_first_block(loop))
            if (instr->type == nir_instr_type_phi &&
                coop_lane_dependent(&nir_instr_as_phi(instr)->def, states))
               return false;
         foreach_list_typed(nir_cf_node, sibling, node, &loop->body)
            if (sibling != child && sibling->type == nir_cf_node_if &&
                coop_lane_dependent(nir_cf_node_as_if(sibling)->condition.ssa, states))
               return false;
      }
   }
   return true;
}

/* The region: a branch every SIMD group leaves together, straight code
 * and one or more tile fills, nothing escaping, and the threadgroup
 * barrier right after it before any consumer reads the tiles. */
static bool
coop_region(nir_if *region, struct coop_fill *fills, unsigned *count, struct coop_scan *scan)
{
   nir_block *after = nir_cf_node_cf_tree_next(&region->cf_node);
   if (!exec_list_is_singular(&region->else_list) ||
       !exec_list_is_empty(&nir_if_first_else_block(region)->instr_list) || !after ||
       !tile_barrier(nir_block_first_instr(after)))
      return false;
   *count = 0;
   bool block = true;
   foreach_list_typed(nir_cf_node, node, node, &region->then_list) {
      if (block) {
         if (node->type != nir_cf_node_block ||
             !coop_scan_block(nir_cf_node_as_block(node), scan, false))
            return false;
      } else {
         if (node->type != nir_cf_node_loop || *count == 8)
            return false;
         fills[*count] = (struct coop_fill){0};
         if (!coop_rows(nir_cf_node_as_loop(node), &fills[*count], scan))
            return false;
         ++*count;
      }
      block = !block;
   }
   if (!*count || block)
      return false;
   /* Only the two exit breaks of every fill. */
   if (coop_jumps(&region->cf_node) != 2 * *count)
      return false;
   return true;
}

/* A value computed where every entering invocation runs: before the row
 * loop or in its header. A collective inside a branch some lanes skip
 * would see fewer lanes than the evaluation assumes. */
static bool
coop_whole_region(nir_def *def, const struct coop_fill *fill)
{
   nir_block *block = nir_def_instr(def)->block;
   if (block == nir_loop_first_block(fill->rows))
      return true;
   for (nir_cf_node *node = &block->cf_node; node; node = node->parent)
      if (node == &fill->rows->cf_node)
         return false;
   return true;
}

/* The columns the entering lanes write, from the rank and stride the
 * collectives evaluate to: exactly the width, each column once. */
static bool
coop_cover(const struct coop_fill *fill, unsigned wave, const struct coop_lanes *lanes,
           unsigned threads)
{
   bool used[32] = {false};
   const uint64_t mask = fill->col->def.bit_size == 64 ? ~0ull : 0xffffffffu;
   for (unsigned x = 0; x < threads; ++x) {
      if (!(lanes->words[x / 32] & (1u << (x % 32))))
         continue;
      uint64_t rank, step = 0, enter = 1;
      unsigned budget = 16384;
      if (!coop_whole_region(fill->rank, fill) || !coop_whole_region(fill->step, fill) ||
          (fill->guard && !coop_whole_region(fill->guard->condition.ssa, fill)))
         return false;
      if (!coop_value(nir_get_scalar(fill->rank, 0), x, wave, lanes, &budget, &rank) ||
          !coop_value(nir_get_scalar(fill->step, 0), x, wave, lanes, &budget, &step) ||
          (fill->guard && !coop_value(nir_get_scalar(fill->guard->condition.ssa, 0), x, wave,
                                      lanes, &budget, &enter)))
         return false;
      if (!enter)
         continue;
      for (uint64_t col = rank, trips = 0;; ++trips) {
         if (trips > 32 || col >= fill->width || used[col])
            return false;
         used[col] = true;
         col = (col + step) & mask;
         if (col >= fill->width)
            break;
      }
   }
   for (uint32_t c = 0; c < fill->width; ++c)
      if (!used[c])
         return false;
   return true;
}

/* Every (row, column) of the fill is a dword of its own inside the shared
 * allocation that the bounds test admits, so the test folds away. */
#define COOP_SHARED_DWORDS 8192

static bool
coop_addresses(struct coop_fill *fill, nir_shader *nir, struct hash_table *states, uint8_t *seen)
{
   nir_def *addr = tile_operand(fill->bound->condition.ssa, nir_op_uge, 1);
   nir_def *limit = tile_operand(fill->bound->condition.ssa, nir_op_uge, 0);
   uint64_t bound;
   bool below = false;
   if (!addr || !coop_literal(limit, &bound)) {
      addr = tile_operand(fill->bound->condition.ssa, nir_op_ult, 0);
      limit = tile_operand(fill->bound->condition.ssa, nir_op_ult, 1);
      below = true;
      if (!addr || !coop_literal(limit, &bound))
         return false;
   }
   const nir_scalar offset = nir_get_scalar(fill->store->src[1].ssa, 0);
   const nir_scalar address = nir_get_scalar(addr, 0);
   if (!coop_strict(offset, fill, 16) || !coop_strict(address, fill, 16) ||
       !coop_leaves(fill->store->src[0].ssa, fill, states, 64))
      return false;
   /* Any other branch in the column loop reads only (row, column) and
    * uniform values: it selects the same value for a cell whoever
    * computes it. */
   fill->load_count = 0;
   nir_foreach_block_in_cf_node(block, &fill->cols->cf_node) {
      nir_if *branch = nir_block_get_following_if(block);
      if (!branch || branch == fill->bound || branch == fill->col_exit)
         continue;
      /* A branch selecting a loaded value: it reads a buffer no invocation
       * writes through an address already selected safe, so it may run
       * unconditionally. Anything else keeps its place. */
      if (!coop_leaves(branch->condition.ssa, fill, states, 64))
         return false;
      if (!exec_list_is_singular(&branch->then_list) || !exec_list_is_singular(&branch->else_list))
         continue;
      struct coop_scan pure = {0};
      if (!coop_scan_block(nir_if_first_then_block(branch), &pure, false) || pure.barrier_count ||
          fill->load_count == ARRAY_SIZE(fill->loads))
         continue;
      /* Running the load where the guard says no must not fault: a
       * descriptor read returns zero out of range, a raw pointer may not. */
      bool descriptor_reads = true;
      nir_foreach_instr(instr, nir_if_first_then_block(branch))
         descriptor_reads &= instr->type != nir_instr_type_intrinsic ||
                             (nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_global &&
                              nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_global_constant &&
                              nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_global_offset);
      if (!descriptor_reads)
         continue;
      fill->loads[fill->load_count++] = branch;
   }
   const uint64_t base = nir_intrinsic_base(fill->store);
   if (nir_intrinsic_align_mul(fill->store) < 4 || nir_intrinsic_align_offset(fill->store))
      return false;
   /* Every cell is a dword of the allocation, and no two share one; the
    * caller hands the same map to every fill of the region, so two fills
    * never meet in a cell either: their order was a SIMD group's, and
    * threads of other groups would no longer keep it. */
   for (uint64_t r = 0; r < fill->count; ++r) {
      for (uint64_t c = 0; c < fill->width; ++c) {
         unsigned budget = 256;
         uint64_t at, full;
         if (!coop_index(offset, fill, r, c, &budget, &at) ||
             !coop_index(address, fill, r, c, &budget, &full) || (base + at) & 3 ||
             base + at + 4 > nir->info.shared_size || (base + at) / 4 >= COOP_SHARED_DWORDS ||
             (below ? full >= bound : full > bound) ||
             seen[(base + at) / 4]++)
            return false;
      }
   }
   return true;
}

/* The invocations that enter the region, and that at least one does. */
static bool
coop_entering(const nir_if *region, unsigned wave, unsigned threads, struct hash_table *states,
              struct coop_lanes *lanes)
{
   const nir_scalar cond = nir_get_scalar(region->condition.ssa, 0);
   const bool uniform = !coop_lane_dependent(region->condition.ssa, states);
   for (unsigned x = 0; x < threads; ++x) {
      uint64_t value = 1;
      unsigned budget = 4096;
      if (!uniform && !coop_value(cond, x, wave, NULL, &budget, &value))
         return false;
      if (value)
         lanes->words[x / 32] |= 1u << (x % 32);
   }
   for (unsigned x = 0; x < threads; ++x)
      if (lanes->words[x / 32] & (1u << (x % 32)))
         return true;
   return false;
}

/* Rewrite every use of a counter except the named users, collected
 * before new readers of the counter appear. */
static void
coop_redirect(nir_def *counter, nir_def *value, nir_instr *const *keep, unsigned kept)
{
   /* Every use: a bounded array would leave the uses past its end reading
    * the counter that the caller removes next. */
   struct util_dynarray uses;
   util_dynarray_init(&uses, NULL);
   nir_foreach_use_including_if(src, counter)
      if (!nir_src_is_if(src)) {
         bool skip = false;
         for (unsigned i = 0; i < kept && !skip; ++i)
            skip |= nir_src_use_instr(src) == keep[i];
         if (!skip)
            util_dynarray_append(&uses, src);
      }
   util_dynarray_foreach(&uses, nir_src *, use)
      nir_src_rewrite(*use, value);
   util_dynarray_fini(&uses);
}

/* Select a loaded value instead of branching to it: the load itself is
 * safe whatever the guard says, and a straight line of loads lets the
 * scheduler keep several in flight. */
static void
coop_flatten_load(nir_builder *b, nir_if *guard)
{
   nir_block *join = nir_cf_node_cf_tree_next(&guard->cf_node);
   nir_phi_instr *phi = NULL;
   nir_foreach_instr(instr, join) {
      if (instr->type != nir_instr_type_phi)
         break;
      if (phi)
         return;
      phi = nir_instr_as_phi(instr);
   }
   nir_def *loaded = NULL, *other = NULL;
   if (!phi || !exec_list_is_empty(&nir_if_first_else_block(guard)->instr_list))
      return;
   nir_foreach_phi_src(src, phi) {
      if (src->pred == nir_if_last_then_block(guard) && !loaded)
         loaded = src->src.ssa;
      else if (src->pred == nir_if_last_else_block(guard) && !other)
         other = src->src.ssa;
      else
         return;
   }
   if (!loaded || !other)
      return;
   nir_cursor at = nir_before_cf_node(&guard->cf_node);
   nir_foreach_instr_safe(instr, nir_if_first_then_block(guard))
      nir_instr_move(at, instr);
   b->cursor = nir_before_cf_node(&guard->cf_node);
   nir_def *value = nir_bcsel(b, guard->condition.ssa, loaded, other);
   nir_def_replace(&phi->def, value);
   nir_cf_node_remove(&guard->cf_node);
}

/* Hand the cells to every thread: column t % W, rows t / W stepping by
 * T / W. The loads and the store stay as they are and keep reading the
 * counters; only who takes which iteration changes. The row counter
 * becomes a plain 32-bit trip count so the loop analysis still sees it. */
static void
coop_retarget(struct coop_fill *fill, nir_builder *b, nir_def *thread, unsigned threads)
{
   const unsigned width = fill->width, per = threads / width;
   nir_loop *rows = fill->rows;
   b->cursor = nir_before_cf_node(&rows->cf_node);
   nir_def *column = nir_iand_imm(b, thread, width - 1);
   nir_def *first = nir_ushr_imm(b, thread, util_logbase2(width));
   if (fill->col->def.bit_size == 64)
      column = nir_u2u64(b, column);

   /* One iteration at the thread's own column: the loop goes away and
    * its body takes the loop's place. */
   nir_def *stride = nir_phi_get_src_from_block(fill->col, nir_loop_last_block(fill->cols))->src.ssa;
   nir_alu_instr *comparison = nir_def_as_alu(fill->col_exit->condition.ssa);
   nir_instr *keep[2] = {nir_def_instr(stride)};
   coop_redirect(&fill->col->def, column, keep, 1);
   /* The exit comparison reads the stride: it goes first. */
   nir_cf_node_remove(&fill->col_exit->cf_node);
   nir_instr_remove(&comparison->instr);
   nir_instr_remove(nir_def_instr(stride));
   nir_instr_remove(&fill->col->instr);
   nir_cf_list body;
   nir_cf_extract(&body, nir_after_phis(nir_loop_first_block(fill->cols)),
                  nir_after_block(nir_loop_last_block(fill->cols)));
   nir_cf_reinsert(&body, nir_after_cf_node(&fill->cols->cf_node));
   nir_cf_node_remove(&fill->cols->cf_node);
   for (unsigned i = 0; i < fill->load_count; ++i)
      coop_flatten_load(b, fill->loads[i]);

   /* Iteration s of a thread takes row first + s * per, s < count / per. */
   nir_def *step = nir_phi_get_src_from_block(fill->row, nir_loop_last_block(rows))->src.ssa;
   nir_phi_instr *count = nir_phi_instr_create(b->shader);
   nir_def_init(&count->instr, &count->def, 1, 32);
   b->cursor = nir_before_cf_node(&rows->cf_node);
   nir_phi_instr_add_src(count, nir_loop_predecessor_block(rows), nir_imm_int(b, 0));
   b->cursor = nir_before_block(nir_loop_first_block(rows));
   nir_builder_instr_insert(b, &count->instr);
   b->cursor = nir_before_instr(nir_def_instr(step));
   nir_def *next = nir_iadd_imm(b, &count->def, 1);
   nir_phi_src *back = nir_phi_instr_add_src(count, nir_loop_last_block(rows), next);
   /* The phi is in the shader: its new source joins the def's uses. */
   list_addtail(&back->src.use_link, &next->uses);
   b->cursor = nir_after_phis(nir_loop_first_block(rows));
   nir_def *row = nir_iadd(b, nir_imul_imm(b, &count->def, per), first);
   if (fill->row->def.bit_size == 64)
      row = nir_u2u64(b, row);
   nir_alu_instr *test = nir_def_as_alu(fill->row_exit->condition.ssa);
   keep[1] = &test->instr;
   coop_redirect(&fill->row->def, row, keep, 2);
   b->cursor = nir_before_instr(&test->instr);
   nir_src_rewrite(&fill->row_exit->condition, nir_ieq_imm(b, next, fill->count / per));
   /* The old counter, its step and its test are dead together. */
   nir_instr_remove(&test->instr);
   nir_instr_remove(nir_def_instr(step));
   nir_instr_remove(&fill->row->instr);
   /* Both branches sit inside the row loop: the constant must precede it. */
   b->cursor = nir_before_cf_node(&rows->cf_node);
   if (fill->guard)
      nir_src_rewrite(&fill->guard->condition, nir_imm_true(b));
   nir_src_rewrite(&fill->bound->condition, nir_imm_true(b));
}

/* A region one Metal SIMD group enters as a whole to fill tiles of
 * shared memory, post-dominated by the threadgroup barrier: let all
 * threads of the workgroup fill them instead. */
static bool
widen_coop_tile_fill(nir_shader *nir, unsigned wave)
{
   const uint16_t *local = nir->info.workgroup_size;
   if (wave != 64 || nir->info.workgroup_size_variable || local[1] != 1 || local[2] != 1 ||
       local[0] % wave || !local[0] || local[0] > 128 || !nir->info.shared_size)
      return false;
   const unsigned threads = local[0];
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   struct util_dynarray regions;
   util_dynarray_init(&regions, NULL);
   nir_foreach_block(block, impl) {
      nir_if *region = nir_block_get_following_if(block);
      if (region)
         util_dynarray_append(&regions, region);
   }
   struct hash_table *states = _mesa_pointer_hash_table_create(NULL);
   nir_builder b = nir_builder_create(impl);
   nir_def *thread = NULL;
   bool progress = false;
   util_dynarray_foreach(&regions, nir_if *, entry) {
      nir_if *region = *entry;
      struct coop_scan scan = {0};
      struct coop_fill fills[8];
      unsigned n = 0;
      if (coop_live_outs(region) || !coop_region(region, fills, &n, &scan) ||
          !coop_uniform_enclosure(&region->cf_node, states))
         continue;
      struct coop_lanes lanes = {0};
      if (!coop_entering(region, wave, threads, states, &lanes))
         continue;
      bool ok = true;
      uint8_t seen[COOP_SHARED_DWORDS] = {0};
      for (unsigned f = 0; ok && f < n; ++f) {
         const unsigned per = threads / fills[f].width;
         ok = threads % fills[f].width == 0 && fills[f].count % per == 0 && fills[f].count >= per &&
              !nir_def_used_by_if(&fills[f].row->def) && !nir_def_used_by_if(&fills[f].col->def) &&
              coop_cover(&fills[f], wave, &lanes, threads) &&
              coop_addresses(&fills[f], nir, states, seen);
      }
      if (!ok)
         continue;
      if (!thread) {
         b.cursor = nir_before_block(nir_start_block(impl));
         thread = nir_load_local_invocation_index(&b);
      }
      for (unsigned f = 0; f < n; ++f)
         coop_retarget(&fills[f], &b, thread, threads);
      for (unsigned k = 0; k < scan.barrier_count; ++k)
         nir_instr_remove(&scan.barriers[k]->instr);
      b.cursor = nir_before_cf_node(&region->cf_node);
      nir_src_rewrite(&region->condition, nir_imm_true(&b));
      progress = true;
   }
   util_dynarray_fini(&regions);
   _mesa_hash_table_destroy(states, NULL);
   return nir_progress(progress, impl, nir_metadata_control_flow);
}
