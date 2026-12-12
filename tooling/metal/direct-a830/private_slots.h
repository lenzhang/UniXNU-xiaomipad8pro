/* SPDX-License-Identifier: MIT */
#pragma once

#include "nir_builder.h"
#include "util/u_dynarray.h"

/* A flattened private frame may contain both data and the byte offsets
 * of that data. Ordinary copy propagation must assume any indirect store
 * can overwrite the offsets. Prove otherwise for a closed scalar array. */
struct private_slot {
   nir_intrinsic_instr *init;
   bool multiple, indirect, assumed;
};

struct private_frame {
   nir_variable *var;
   struct private_slot *slots;
   unsigned length;
   struct util_dynarray accesses, refinements;
};

struct frame_refinement {
   nir_src *src;
   uint32_t value;
};

static bool
collect_frame(struct private_frame *frame, nir_function_impl *impl)
{
   bool indirect = false;
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_deref)
            continue;
         nir_deref_instr *root = nir_instr_as_deref(instr);
         if (root->deref_type != nir_deref_type_var || root->var != frame->var)
            continue;
         nir_foreach_use_including_if(src, &root->def) {
            if (nir_src_is_if(src) || nir_src_use_instr(src)->type != nir_instr_type_deref)
               return false;
            nir_deref_instr *d = nir_instr_as_deref(nir_src_use_instr(src));
            if (d->deref_type != nir_deref_type_array || src != &d->parent ||
                nir_src_bit_size(d->arr.index) != 32)
               return false;
            nir_foreach_use_including_if(use, &d->def) {
               if (nir_src_is_if(use) || nir_src_use_instr(use)->type != nir_instr_type_intrinsic)
                  return false;
               nir_intrinsic_instr *intr = nir_instr_as_intrinsic(nir_src_use_instr(use));
               if (use != &intr->src[0] || (intr->intrinsic != nir_intrinsic_load_deref &&
                   intr->intrinsic != nir_intrinsic_store_deref) || nir_intrinsic_access(intr))
                  return false;
               if (intr->num_components != 1 || (intr->intrinsic == nir_intrinsic_store_deref &&
                   nir_intrinsic_write_mask(intr) != 1))
                  return false;
               util_dynarray_append(&frame->accesses, intr);
               if (!nir_src_is_const(d->arr.index)) {
                  indirect = true;
                  continue;
               }
               unsigned index = nir_src_as_uint(d->arr.index);
               if (index >= frame->length)
                  return false;
               if (intr->intrinsic == nir_intrinsic_store_deref) {
                  struct private_slot *slot = &frame->slots[index];
                  slot->multiple |= slot->init != NULL;
                  slot->init = intr;
               }
            }
         }
      }
   }
   return indirect;
}

static struct private_slot *
frame_constant(struct private_frame *frame, nir_intrinsic_instr *load)
{
   if (load->intrinsic != nir_intrinsic_load_deref)
      return NULL;
   nir_deref_instr *d = nir_src_as_deref(load->src[0]);
   if (d->deref_type != nir_deref_type_array || !nir_src_is_const(d->arr.index) ||
       nir_deref_instr_get_variable(d) != frame->var)
      return NULL;
   struct private_slot *slot = &frame->slots[nir_src_as_uint(d->arr.index)];
   nir_intrinsic_instr *init = slot->init;
   if (!init || slot->multiple || !nir_src_is_const(init->src[1]) ||
       init->instr.index >= load->instr.index ||
       !nir_block_dominates(init->instr.block, load->instr.block))
      return NULL;
   return slot;
}

/* Follow a bounded phi web, including loop-carried copies. Every defined
 * entry must agree. A cycle alone supplies no value, nor does undef. */
static bool
frame_pointer(struct private_frame *frame, nir_def *def, nir_def **path, unsigned depth,
              unsigned *budget, bool *known, uint32_t *value)
{
   if (!*budget || depth == 16 || def->bit_size != 32 || def->num_components != 1)
      return false;
   --*budget;
   uint32_t v;
   if (nir_def_is_const(def)) {
      v = nir_scalar_as_uint(nir_get_scalar(def, 0));
   } else if (nir_def_is_intrinsic(def)) {
      struct private_slot *slot = frame_constant(frame, nir_def_as_intrinsic(def));
      if (!slot)
         return false;
      slot->assumed = true;
      v = nir_src_as_uint(slot->init->src[1]);
   } else if (nir_def_instr_type(def) == nir_instr_type_phi) {
      for (unsigned i = 0; i < depth; ++i)
         if (path[i] == def)
            return true;
      path[depth] = def;
      nir_src *undef = NULL;
      nir_foreach_phi_src(src, nir_def_as_phi(def)) {
         if (nir_src_is_undef(src->src)) {
            if (undef)
               return false;
            undef = &src->src;
            continue;
         }
         if (!frame_pointer(frame, src->src.ssa, path, depth + 1, budget, known, value))
            return false;
      }
      if (undef) {
         /* Only refine a merge with a concrete, agreeing incoming value.
          * Record the choice on the phi edge so it also holds at codegen. */
         bool concrete = false;
         nir_foreach_phi_src(src, nir_def_as_phi(def))
            concrete |= nir_src_is_const(src->src) || nir_src_is_intrinsic(src->src);
         if (!concrete || !*known)
            return false;
         struct frame_refinement r = {undef, *value};
         util_dynarray_append(&frame->refinements, r);
      }
      return true;
   } else {
      return false;
   }
   if (*known && *value != v)
      return false;
   *known = true;
   *value = v;
   return true;
}

static bool
frame_store_index(struct private_frame *frame, nir_def *index, uint32_t *word)
{
   uint32_t offset = 0;
   if (!nir_def_is_alu(index))
      return false;
   nir_alu_instr *alu = nir_def_as_alu(index);
   if (alu->op == nir_op_iadd && nir_src_is_const(alu->src[1].src) &&
       nir_src_num_components(alu->src[1].src) == 1 && nir_def_is_alu(alu->src[0].src.ssa)) {
      offset = nir_src_as_uint(alu->src[1].src);
      alu = nir_def_as_alu(alu->src[0].src.ssa);
   }
   if (alu->def.num_components != 1 || alu->op != nir_op_ushr ||
       nir_src_num_components(alu->src[1].src) != 1 || !nir_src_is_const(alu->src[1].src) ||
       nir_src_as_uint(alu->src[1].src) != 2)
      return false;
   nir_def *path[16];
   unsigned budget = 64;
   bool known = false;
   uint32_t bytes;
   if (!frame_pointer(frame, alu->src[0].src.ssa, path, 0, &budget, &known, &bytes) || !known)
      return false;
   *word = (bytes >> 2) + offset;
   return *word < frame->length;
}

static bool
propagate_frame(nir_builder *b, struct private_frame *frame)
{
   /* Induction over stores: under the provisional constants, no first
    * indirect clobber of an assumed slot may exist. Check even stores on
    * branches that might become dead. Do not assume anything about reads
    * before initialization or replace the original bounds predicates. */
   util_dynarray_foreach(&frame->accesses, nir_intrinsic_instr *, p) {
      if ((*p)->intrinsic != nir_intrinsic_store_deref)
         continue;
      nir_src index = nir_src_as_deref((*p)->src[0])->arr.index;
      if (nir_src_is_const(index))
         continue;
      uint32_t word;
      if (!frame_store_index(frame, index.ssa, &word))
         return false;
      frame->slots[word].indirect = true;
   }
   for (unsigned i = 0; i < frame->length; ++i)
      if (frame->slots[i].indirect && frame->slots[i].assumed)
         return false;
   b->cursor = nir_before_impl(b->impl);
   util_dynarray_foreach(&frame->refinements, struct frame_refinement, r)
      nir_src_rewrite(r->src, nir_imm_int(b, r->value));
   bool progress = frame->refinements.size != 0;
   util_dynarray_foreach(&frame->accesses, nir_intrinsic_instr *, p) {
      struct private_slot *slot = frame_constant(frame, *p);
      if (slot && !slot->indirect) {
         nir_def_rewrite_uses(&(*p)->def, slot->init->src[1].ssa);
         progress = true;
      }
   }
   return progress;
}

/* Keep the indexed prefix addressable, but separate constant-only words
 * beyond its proven range. SSA then removes the tail entirely. */
static bool
split_frame_tail(nir_builder *b, struct private_frame *frame)
{
   struct hash_table *ranges = _mesa_pointer_hash_table_create(NULL);
   uint32_t max = 0;
   util_dynarray_foreach(&frame->accesses, nir_intrinsic_instr *, p) {
      nir_src index = nir_src_as_deref((*p)->src[0])->arr.index;
      if (!nir_src_is_const(index)) {
         uint32_t u = nir_unsigned_upper_bound(b->shader, ranges, nir_get_scalar(index.ssa, 0));
         max = MAX2(max, u);
      }
   }
   _mesa_hash_table_destroy(ranges, NULL);
   if (max >= 64 || max + 1 >= frame->length)
      return false;
   nir_variable *tail = NULL;
   util_dynarray_foreach(&frame->accesses, nir_intrinsic_instr *, p) {
      nir_src index = nir_src_as_deref((*p)->src[0])->arr.index;
      if (!nir_src_is_const(index) || nir_src_as_uint(index) <= max)
         continue;
      if (!tail) {
         const struct glsl_type *type = glsl_array_type(glsl_uint_type(), frame->length - max - 1, 0);
         tail = nir_local_variable_create(b->impl, type, "frame_tail");
      }
      b->cursor = nir_before_instr(&(*p)->instr);
      nir_deref_instr *d = nir_build_deref_array_imm(b, nir_build_deref_var(b, tail),
                                                      nir_src_as_uint(index) - max - 1);
      nir_src_rewrite(&(*p)->src[0], &d->def);
   }
   return tail != NULL;
}

static bool
compact_private_frames(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   bool progress = false;
   nir_foreach_function_temp_variable_safe(var, impl) {
      if (!glsl_type_is_array(var->type) || glsl_get_array_element(var->type) != glsl_uint_type() ||
          glsl_get_length(var->type) > 4096 || var->constant_initializer || var->data.access)
         continue;
      nir_metadata_require(impl, nir_metadata_dominance | nir_metadata_instr_index);
      struct private_frame frame = {.var = var, .length = glsl_get_length(var->type)};
      frame.slots = calloc(frame.length, sizeof(*frame.slots));
      if (!frame.slots)
         continue;
      util_dynarray_init(&frame.accesses, NULL);
      util_dynarray_init(&frame.refinements, NULL);
      if (collect_frame(&frame, impl) &&
          (propagate_frame(&b, &frame) || split_frame_tail(&b, &frame)))
         progress |= nir_progress(true, impl, nir_metadata_control_flow);
      util_dynarray_fini(&frame.refinements);
      util_dynarray_fini(&frame.accesses);
      free(frame.slots);
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

static bool
private_array_child(nir_src *use)
{
   if (nir_src_is_if(use) || nir_src_use_instr(use)->type != nir_instr_type_deref)
      return false;
   nir_deref_instr *child = nir_instr_as_deref(nir_src_use_instr(use));
   return child->deref_type == nir_deref_type_array && use == &child->parent;
}

/* Bound the search even for cyclic phis. A select can pick either
 * input, including on unordered floating point comparisons. */
static bool
private_index_fits(nir_def *index, unsigned length, unsigned *budget)
{
   if (!*budget || !index || index->num_components != 1 || index->bit_size != 32)
      return false;
   --*budget;
   if (nir_def_is_const(index))
      return nir_scalar_as_uint(nir_get_scalar(index, 0)) < length;
   if (nir_def_instr_type(index) == nir_instr_type_phi) {
      nir_foreach_phi_src(src, nir_instr_as_phi(nir_def_instr(index)))
         if (!private_index_fits(src->src.ssa, length, budget))
            return false;
      return true;
   }
   if (!nir_def_is_alu(index))
      return false;
   nir_alu_instr *alu = nir_def_as_alu(index);
   if (alu->op == nir_op_umin)
      return private_index_fits(alu->src[1].src.ssa, length, budget);
   return alu->op == nir_op_bcsel &&
          private_index_fits(alu->src[1].src.ssa, length, budget) &&
          private_index_fits(alu->src[2].src.ssa, length, budget);
}

struct private_arrays {
   nir_variable *vars[4];
   unsigned count, bytes;
};

/* Collect only direct, nonescaping scalar array accesses. */
static bool
bounded_private_arrays(nir_shader *nir, unsigned max_bytes, struct private_arrays *set)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_deref)
            continue;
         nir_deref_instr *d = nir_instr_as_deref(instr);
         if (!nir_deref_mode_may_be(d, nir_var_function_temp))
            continue;
         if (!nir_deref_mode_must_be(d, nir_var_function_temp))
            return false;
         if (d->deref_type == nir_deref_type_var) {
            nir_foreach_use_including_if(use, &d->def)
               if (!private_array_child(use))
                  return false;
            continue;
         }
         if (d->deref_type != nir_deref_type_array || nir_src_bit_size(d->arr.index) != 32)
            return false;
         const glsl_type *parent = nir_deref_instr_parent(d)->type;
         if (!glsl_type_is_array(parent) || glsl_get_explicit_stride(parent))
            return false;
         unsigned length = glsl_get_length(parent);
         nir_def *index = d->arr.index.ssa;
         unsigned budget = 16;
         if (!private_index_fits(index, length, &budget))
            return false;
         nir_foreach_use_including_if(use, &d->def) {
            if (nir_src_is_if(use))
               return false;
            nir_instr *next = nir_src_use_instr(use);
            if (private_array_child(use))
               continue;
            if (next->type != nir_instr_type_intrinsic)
               return false;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(next);
            if ((intr->intrinsic != nir_intrinsic_load_deref &&
                 intr->intrinsic != nir_intrinsic_store_deref) ||
                use != &intr->src[0] || nir_intrinsic_access(intr))
               return false;
         }
         if (nir_def_is_const(index))
            continue;
         nir_variable *var = nir_deref_instr_get_variable(d);
         unsigned i = 0;
         while (i < set->count && set->vars[i] != var)
            ++i;
         if (i < set->count)
            continue;
         if (!var || set->count == ARRAY_SIZE(set->vars))
            return false;
         const glsl_type *type = var->type;
         unsigned bytes = 4;
         while (glsl_type_is_array(type)) {
            unsigned n = glsl_get_length(type);
            if (!n || n > max_bytes / bytes)
               return false;
            bytes *= n;
            type = glsl_get_array_element(type);
         }
         if (!glsl_type_is_scalar(type) || glsl_get_bit_size(type) != 32)
            return false;
         set->vars[set->count++] = var;
         set->bytes += bytes;
      }
   }
   return set->count != 0;
}

/* Replace tiny indexed private vectors with a tree of direct accesses.
 * The original index is always a valid leaf. Preserve access order so
 * two stores to the same selected component still have last-writer wins. */
static bool
lower_private_vectors(nir_shader *nir)
{
   struct private_arrays set = {0};
   if (nir->info.shared_size || !bounded_private_arrays(nir, 16, &set))
      return false;
   return nir_lower_indirect_derefs_to_if_else_trees(nir, nir_var_function_temp, 4);
}

/* ir3 budgets up to four indirect arrays plus a vec4 when a workgroup
 * must be resident at a barrier. If those arrays already require private
 * memory, leaving a large one live can also spill unrelated loop state.
 * Pack the complete set only when it fits in the same 512-byte unit.
 * Keep each access and every index clamp, including the last element. */
static bool
pack_private_arrays(nir_shader *nir, unsigned reg_bytes)
{
   struct private_arrays set = {0};
   if (reg_bytes >= 512 || !nir->info.uses_control_barrier || nir->scratch_size ||
       !bounded_private_arrays(nir, 512, &set) || set.count < 2 ||
       set.bytes > 512 || set.bytes + 16 <= reg_bytes)
      return false;
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_foreach_function_temp_variable(var, impl)
      var->data.pass_flags = 0;
   return nir_lower_vars_to_scratch(nir, 0, glsl_get_natural_size_align_bytes,
                                    glsl_get_natural_size_align_bytes);
}
