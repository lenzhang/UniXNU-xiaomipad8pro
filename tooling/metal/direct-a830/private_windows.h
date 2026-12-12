/* SPDX-License-Identifier: MIT */
#pragma once

#include "private_slots.h"

/* A temporary can keep data across an entire enclosing loop, even if
 * its first textual use is a store. Use whole top-level control-flow
 * nodes as lifetime units. No two windows may share such a node. */
struct private_windows {
   nir_intrinsic_instr *access[64];
   unsigned count, length, registers;
};

static bool
private_windows(nir_shader *nir, unsigned shared_limit, unsigned reg_bytes,
                struct private_windows *plan)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   const uint16_t *local = nir->info.workgroup_size;
   struct private_arrays set = {0};
   if (!impl->structured || !nir->info.uses_control_barrier || nir->scratch_size ||
       !local[0] || local[1] != 1 || local[2] != 1 || nir->info.shared_size % 4 ||
       nir->info.shared_size >= shared_limit || reg_bytes >= 512 ||
       !bounded_private_arrays(nir, 512, &set) || set.count < 2 ||
       set.bytes > 512 || set.bytes + 16 <= reg_bytes)
      return false;

   for (unsigned k = 0; k < set.count; ++k) {
      nir_variable *var = set.vars[k];
      if (var->constant_initializer || var->pointer_initializer)
         return false;
      const glsl_type *type = var->type;
      while (glsl_type_is_array(type) && glsl_get_length(type) == 1)
         type = glsl_get_array_element(type);
      if (!glsl_type_is_array(type) || !glsl_type_is_scalar(glsl_get_array_element(type)))
         return false;
      plan->length = MAX2(plan->length, glsl_get_length(type));
   }
   unsigned tail = (shared_limit - nir->info.shared_size) / (4 * local[0]);
   if (!tail || tail >= plan->length || (plan->length - tail) * 4 + 16 > reg_bytes)
      return false;
   plan->registers = plan->length - tail;

   unsigned used = 0;
   nir_variable *current = NULL;
   nir_cf_node *last = NULL;
   nir_foreach_block(block, impl) {
      nir_cf_node *region = &block->cf_node;
      while (region->parent != &impl->cf_node)
         region = region->parent;
      nir_foreach_instr(i, block) {
         if (i->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(i);
         if (in->intrinsic != nir_intrinsic_load_deref && in->intrinsic != nir_intrinsic_store_deref)
            continue;
         nir_deref_instr *d = nir_src_as_deref(in->src[0]);
         nir_variable *var = nir_deref_instr_get_variable(d);
         unsigned k = 0;
         while (k < set.count && var != set.vars[k])
            ++k;
         if (k == set.count)
            continue;
         if (var != current) {
            if (region == last || (used & BITFIELD_BIT(k)))
               return false;
            used |= BITFIELD_BIT(k);
            current = var;
         }
         last = region;
         if (plan->count == ARRAY_SIZE(plan->access) || d->deref_type != nir_deref_type_array ||
             !glsl_type_is_scalar(d->type) || in->num_components != 1)
            return false;
         plan->access[plan->count++] = in;
      }
   }
   return used == BITFIELD_MASK(set.count);
}

/* Disjoint windows share one indexed register array and a column-major
 * tail. Each local invocation owns its own dword in each column. The
 * original clamped index remains authoritative, including repeated
 * writes to the final element. No speculative reads of the other bank. */
static void
split_private_windows(nir_shader *nir, const struct private_windows *plan)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   unsigned count = plan->registers, threads = nir->info.workgroup_size[0];
   nir_variable *array = nir_local_variable_create(impl, glsl_array_type(glsl_uint_type(), count, 0),
                                                   "private_window");
   for (unsigned i = 0; i < plan->count; ++i) {
      nir_intrinsic_instr *in = plan->access[i];
      bool store = in->intrinsic == nir_intrinsic_store_deref;
      nir_def *index = nir_src_as_deref(in->src[0])->arr.index.ssa;
      b.cursor = nir_before_instr(&in->instr);
      nir_def *low = nir_ult_imm(&b, index, count);
      nir_def *lane = nir_channel(&b, nir_load_local_invocation_id(&b), 0);
      nir_def *column = nir_imul_imm(&b, nir_iadd_imm(&b, index, -count), threads);
      nir_def *addr = nir_iadd_imm(&b, nir_ishl_imm(&b, nir_iadd(&b, lane, column), 2),
                                   nir->info.shared_size);
      nir_deref_instr *ptr = nir_build_deref_array(&b, nir_build_deref_var(&b, array),
                                                   nir_umin(&b, index, nir_imm_int(&b, count - 1)));
      nir_def *a = NULL, *c = NULL;
      nir_if *branch = nir_push_if(&b, low);
      if (store)
         nir_store_deref(&b, ptr, in->src[1].ssa, 1);
      else
         a = nir_load_deref(&b, ptr);
      nir_push_else(&b, branch);
      if (store)
         nir_store_shared(&b, in->src[1].ssa, addr, .align_mul = 4);
      else
         c = nir_load_shared(&b, 1, 32, addr, .align_mul = 4);
      nir_pop_if(&b, branch);
      if (!store)
         nir_def_rewrite_uses(&in->def, nir_if_phi(&b, a, c));
      nir_instr_remove(&in->instr);
   }
   nir->info.shared_size += 4 * threads * (plan->length - count);
   nir_progress(true, impl, nir_metadata_none);
   nir_opt_dce(nir);
}

static bool
window_entry_source(nir_src *src, void *entry)
{
   return nir_def_block(src->ssa) == entry;
}

/* Make dispatch constants available to ir3's preamble. On the ISAM
 * path the engine guarantees a complete, immutable first dword and
 * recompiles without that descriptor on range or alias loss. Exclude
 * streaming/global reads and retain every result select. */
static bool
hoist_window_words(nir_shader *nir, unsigned descriptors)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_block *entry = nir_start_block(impl);
   nir_if *branch = nir_block_get_following_if(entry);
   if (!branch)
      return false;
   bool moved = false;
   nir_foreach_instr_safe(i, nir_if_first_then_block(branch)) {
      if (i->type == nir_instr_type_intrinsic) {
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(i);
         if (in->intrinsic == nir_intrinsic_load_ssbo) {
            nir_def *resource = in->src[0].ssa;
            if (!nir_def_is_intrinsic(resource) || in->def.bit_size != 32 ||
                in->num_components != 1 || !air_literal(in->src[1].ssa, 0) ||
                nir_intrinsic_access(in) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER))
               continue;
            nir_intrinsic_instr *desc = nir_def_as_intrinsic(resource);
            uint32_t index;
            if (desc->intrinsic != nir_intrinsic_bindless_resource_ir3 ||
                nir_intrinsic_desc_set(desc) != PIANO_DIRECT_STORAGE_SET ||
                !tile_literal(desc->src[0].ssa, &index) || index >= descriptors)
               continue;
         } else if (in->intrinsic == nir_intrinsic_load_ubo) {
            if (!air_literal(in->src[0].ssa, PIANO_DIRECT_AIR_STORAGE_UBO) ||
                !nir_src_is_const(in->src[1]) ||
                nir_intrinsic_access(in))
               continue;
         } else if (in->intrinsic != nir_intrinsic_bindless_resource_ir3) {
            continue;
         }
      } else if (i->type != nir_instr_type_load_const && i->type != nir_instr_type_alu) {
         continue;
      }
      if (nir_foreach_src(i, window_entry_source, entry)) {
         nir_instr_move(nir_after_block(entry), i);
         moved = true;
      }
   }
   return nir_progress(moved, impl, nir_metadata_control_flow);
}
