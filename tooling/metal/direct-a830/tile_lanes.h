/* SPDX-License-Identifier: MIT */
#pragma once

#include "nir_builder.h"
#include "nir_constant_expressions.h"

/* The translator checks every threadgroup access against the memory's size, and a store it cannot prove
 * inside runs under its own branch. MLX's loaders place each thread's cells by signed shorts, divisions and
 * remainders of the thread's number, which range analysis gives up on; ir3 also leaves the size of a wave
 * to the driver, though this compiler fixes it. A threadgroup has at most 1024 threads: ask the check of
 * every one of them, and drop it where they all agree. */

#define THREAD_VALUES (UINT32_C(1) << 20) /* what the values of one shader may take, 8 bytes each */

/* What the values of a def are listed by. A thread's place in its wave says nothing certain of its place
 * in the threadgroup, so a value of both is not listed. */
enum thread_order { THREAD_NONE, THREAD_ANY, THREAD_WAVE, THREAD_LOCAL };

struct thread_list {
   enum thread_order order;
   nir_const_value *values; /* [thread * components + component]; one row for THREAD_ANY */
   bool same; /* a condition that comes out the same for every thread */
};

struct thread_lists {
   struct thread_list *of; /* by def index */
   unsigned defs, threads, wave, local[3];
   uint32_t left;
};

static bool
start_thread_list(struct thread_lists *lists, nir_def *def, enum thread_order order, struct thread_list *list)
{
   const uint32_t rows = order == THREAD_ANY ? 1 : lists->threads, cells = rows * def->num_components;
   if (def->index >= lists->defs || cells > lists->left)
      return false;
   lists->left -= cells;
   list->order = order;
   list->values = rzalloc_array(lists->of, nir_const_value, cells);
   return list->values != NULL;
}

/* A wave's lanes are all counted, though the last wave may lack some: more threads only keep a check. */
static bool
list_thread_place(struct thread_lists *lists, nir_intrinsic_instr *intr, struct thread_list *list)
{
   nir_def *def = &intr->def;
   switch (intr->intrinsic) {
   case nir_intrinsic_load_subgroup_size:
      if (def->bit_size != 32 || !start_thread_list(lists, def, THREAD_ANY, list))
         return false;
      list->values[0].u32 = lists->wave;
      return true;
   case nir_intrinsic_load_subgroup_id:
   case nir_intrinsic_load_subgroup_invocation:
      if (def->bit_size != 32 || !start_thread_list(lists, def, THREAD_WAVE, list))
         return false;
      for (unsigned t = 0; t < lists->threads; ++t)
         list->values[t].u32 = intr->intrinsic == nir_intrinsic_load_subgroup_id ? t / lists->wave : t % lists->wave;
      return true;
   case nir_intrinsic_load_local_invocation_index:
   case nir_intrinsic_load_local_invocation_id: {
      if (def->bit_size != 32)
         return false;
      const unsigned threads = lists->local[0] * lists->local[1] * lists->local[2];
      if (!start_thread_list(lists, def, THREAD_LOCAL, list))
         return false;
      for (unsigned t = 0; t < lists->threads; ++t) {
         const unsigned i = MIN2(t, threads - 1);
         const unsigned at[3] = { i % lists->local[0], i / lists->local[0] % lists->local[1],
                                  i / lists->local[0] / lists->local[1] };
         if (intr->intrinsic == nir_intrinsic_load_local_invocation_index)
            list->values[t].u32 = i;
         else
            for (unsigned c = 0; c < def->num_components; ++c)
               list->values[t * def->num_components + c].u32 = at[c];
      }
      return true;
   }
   default:
      return false;
   }
}

static bool
list_thread_alu(struct thread_lists *lists, nir_alu_instr *alu, unsigned execution_mode, struct thread_list *list)
{
   const nir_op_info *info = &nir_op_infos[alu->op];
   const unsigned components = alu->def.num_components;
   enum thread_order order = THREAD_ANY;
   unsigned bits = nir_alu_type_get_type_size(info->output_type) ? 0 : alu->def.bit_size;
   if (info->output_size)
      return false;
   for (unsigned i = 0; i < info->num_inputs; ++i) {
      nir_def *src = alu->src[i].src.ssa;
      if (info->input_sizes[i] || src->index >= lists->defs || lists->of[src->index].order == THREAD_NONE)
         return false;
      const enum thread_order from = lists->of[src->index].order;
      if (from != THREAD_ANY) {
         if (order != THREAD_ANY && order != from)
            return false;
         order = from;
      }
      if (!bits && !nir_alu_type_get_type_size(info->input_types[i]))
         bits = src->bit_size;
   }
   if (!start_thread_list(lists, &alu->def, order, list))
      return false;
   for (unsigned t = 0; t < (order == THREAD_ANY ? 1 : lists->threads); ++t) {
      for (unsigned c = 0; c < components; ++c) {
         nir_const_value *in[NIR_ALU_MAX_INPUTS];
         for (unsigned i = 0; i < info->num_inputs; ++i) {
            nir_def *src = alu->src[i].src.ssa;
            const struct thread_list *from = &lists->of[src->index];
            in[i] = &from->values[(from->order == THREAD_ANY ? 0 : t) * src->num_components + alu->src[i].swizzle[c]];
         }
         uint16_t poison = 0;
         nir_eval_const_opcode(alu->op, &list->values[t * components + c], &poison, 1, bits ? bits : 32, in,
                               execution_mode);
         if (poison) {
            list->order = THREAD_NONE;
            return false;
         }
      }
   }
   return true;
}

/* Lists every value of the shader that depends on the thread's number alone. lists->of is the caller's to free. */
static bool
list_thread_values(nir_shader *nir, unsigned wave, struct thread_lists *lists)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   const uint16_t *local = nir->info.workgroup_size;
   const unsigned threads = local[0] * local[1] * local[2];
   if (nir->info.workgroup_size_variable || !threads || threads > 1024)
      return false;
   *lists = (struct thread_lists){
      .of = rzalloc_array(NULL, struct thread_list, impl->ssa_alloc),
      .defs = impl->ssa_alloc, .threads = ALIGN_POT(threads, wave), .wave = wave,
      .local = { local[0], local[1], local[2] }, .left = THREAD_VALUES,
   };
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         nir_def *def = nir_instr_def(instr);
         if (!def || def->index >= lists->defs)
            continue;
         struct thread_list list = {0};
         if (instr->type == nir_instr_type_load_const) {
            if (!start_thread_list(lists, def, THREAD_ANY, &list))
               continue;
            memcpy(list.values, nir_instr_as_load_const(instr)->value, def->num_components * sizeof(*list.values));
         } else if (instr->type == nir_instr_type_intrinsic) {
            if (!list_thread_place(lists, nir_instr_as_intrinsic(instr), &list))
               continue;
         } else if (instr->type != nir_instr_type_alu ||
                    !list_thread_alu(lists, nir_instr_as_alu(instr),
                                     nir->info.float_controls_execution_mode, &list)) {
            continue;
         }
         lists->of[def->index] = list;
      }
   }
   return true;
}

/* Replace each condition that comes out the same for every thread of the threadgroup. */
static bool
settle_thread_checks(nir_shader *nir, unsigned wave)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   struct thread_lists lists;
   if (!list_thread_values(nir, wave, &lists))
      return false;
   nir_builder b = nir_builder_create(impl);
   bool progress = false;
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         nir_def *def = nir_instr_def(instr);
         if (instr->type != nir_instr_type_alu || def->index >= lists.defs || def->bit_size != 1 ||
             def->num_components != 1 || lists.of[def->index].order == THREAD_NONE)
            continue;
         const struct thread_list *list = &lists.of[def->index];
         bool same = true;
         for (unsigned t = 1; same && list->order != THREAD_ANY && t < lists.threads; ++t)
            same = list->values[t].b == list->values[0].b;
         lists.of[def->index].same = same;
      }
   }
   /* Only now: a constant made on the way would be a value the lists do not know. */
   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         nir_def *def = nir_instr_def(instr);
         if (!def || def->index >= lists.defs || !lists.of[def->index].same)
            continue;
         b.cursor = nir_after_instr(instr);
         nir_def_replace(def, nir_imm_bool(&b, lists.of[def->index].values[0].b));
         progress = true;
      }
   }
   ralloc_free(lists.of);
   return nir_progress(progress, impl, nir_metadata_control_flow);
}
