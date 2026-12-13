/* SPDX-License-Identifier: MIT */
#pragma once

#include "tile_remainder.h"
#include "nir_instr_set.h"

/* A rectangular export often contains an unguarded interior and a list
 * of individually guarded edges. Work on a clone, before CSE makes the
 * interior share computations across unrelated edge predicates. */
static unsigned
export_edges(nir_if *branch, nir_if **edges)
{
   nir_block *after = nir_cf_node_as_block(nir_cf_node_next(&branch->cf_node));
   if (nir_block_first_instr(after) && nir_block_first_instr(after)->type == nir_instr_type_phi)
      return 0;
   nir_block *p = nir_if_first_else_block(branch);
   unsigned n = 0;
   while (!nir_block_first_instr(p)) {
      if (p == nir_if_last_else_block(branch))
         return n;
      nir_if *e = nir_block_get_following_if(p);
      if (!e || n == 8 || nir_if_first_else_block(e) != nir_if_last_else_block(e) ||
          nir_block_first_instr(nir_if_first_else_block(e)))
         break;
      edges[n++] = e;
      p = nir_cf_node_as_block(nir_cf_node_next(&e->cf_node));
   }
   return 0;
}

static bool
export_available(nir_src *src, void *pre)
{
   return nir_block_dominates(nir_def_block(src->ssa), pre);
}

/* Normalize different spellings of external parameters (e.g. a vector
 * channel versus a scalar). Never lift a memory operation, floating-point
 * computation, synchronization or loop-carried value. */
static bool
export_inputs(nir_builder *b, nir_block *pre, nir_if *branch)
{
   unsigned stores = 0;
   nir_block *last = nir_if_last_else_block(branch);
   for (nir_block *p = nir_if_first_then_block(branch); p != last; p = nir_block_cf_tree_next(p)) {
      nir_foreach_instr_safe(i, p) {
         switch (i->type) {
         case nir_instr_type_intrinsic:
            switch (nir_instr_as_intrinsic(i)->intrinsic) {
            case nir_intrinsic_store_global_offset:
               stores++;
               break;
            case nir_intrinsic_load_ubo:
            case nir_intrinsic_load_ssbo:
            case nir_intrinsic_bindless_resource_ir3:
               break;
            default:
               return false;
            }
            continue;
         case nir_instr_type_jump: {
            /* Only clone breaks resolved inside the exported nest. */
            nir_cf_node *owner = p->cf_node.parent;
            while (owner != &branch->cf_node && owner->type == nir_cf_node_if)
               owner = owner->parent;
            if (owner->type != nir_cf_node_loop || nir_instr_as_jump(i)->type != nir_jump_break)
               return false;
            continue;
         }
         case nir_instr_type_phi:
            continue;
         case nir_instr_type_load_const:
            break;
         case nir_instr_type_alu: {
            nir_alu_instr *alu = nir_instr_as_alu(i);
            for (unsigned k = 0; k < nir_op_infos[alu->op].num_inputs; ++k) {
               nir_alu_src *src = &alu->src[k];
               if (src->src.ssa->num_components > 1 && nir_ssa_alu_instr_src_components(alu, k) == 1 &&
                   export_available(&src->src, pre)) {
                  b->cursor = nir_after_block(pre);
                  nir_src_rewrite(&src->src, nir_channel(b, src->src.ssa, src->swizzle[0]));
                  src->swizzle[0] = 0;
               }
            }
            if ((alu->op != nir_op_ishl && alu->op != nir_op_iadd && alu->op != nir_op_bcsel) ||
                !nir_foreach_src(i, export_available, pre))
               continue;
            break;
         }
         default:
            return false;
         }
         nir_instr_move(nir_after_block(pre), i);
      }
   }
   struct set set;
   nir_instr_set_init(&set, NULL);
   nir_foreach_instr_safe(i, pre) {
      if ((i->type == nir_instr_type_load_const || i->type == nir_instr_type_alu) &&
          nir_instr_set_add_or_rewrite(&set, i, NULL))
         nir_instr_remove(i);
   }
   nir_instr_set_fini(&set);
   return stores >= 16;
}

/* Compare two complete then lists. Map their final fallthroughs to
 * each other, never jumps out of either region. */
static bool
export_same(nir_block *pre, nir_if *a, nir_if *b, struct remainder_match *m)
{
   m->header = pre;
   m->first = nir_if_first_then_block(a);
   m->tail = nir_if_first_then_block(b);
   m->latch = nir_if_first_else_block(a);
   m->exit = nir_if_first_else_block(b);
   m->map = _mesa_pointer_hash_table_create(NULL);
   nir_block *end;
   bool ok = remainder_body(m, &end);
   _mesa_hash_table_destroy(m->map, NULL);
   return ok;
}

static nir_if *
export_loop(nir_shader *nir, nir_block *pre, nir_if **edges, unsigned n, nir_def *interior)
{
   nir_builder b = nir_builder_create(nir_shader_get_entrypoint(nir));
   /* Components split out of the same original list must not feed
    * later components. In particular, a common SSA source in the two
    * lists must not be a result computed by the first list. */
   for (unsigned k = 0; k < n; ++k) {
      nir_block *first = nir_if_first_then_block(edges[k]);
      nir_block *end = nir_if_first_else_block(edges[k]);
      for (nir_block *p = first; p != end; p = nir_block_cf_tree_next(p)) {
         nir_foreach_instr(i, p) {
            nir_def *v = nir_instr_def(i);
            if (!v)
               continue;
            nir_foreach_use_including_if(src, v) {
               unsigned use = nir_src_get_block(src)->index;
               if (use < first->index || use >= end->index)
                  return NULL;
            }
         }
      }
   }
   struct remainder_match match[8] = {0};
   for (unsigned k = 1; k < n; ++k)
      if (!export_same(pre, edges[k], edges[0], &match[k]))
         return NULL;

   b.cursor = nir_after_block(pre);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_loop *loop = nir_push_loop(&b);
   loop->control = nir_loop_control_dont_unroll;
   nir_phi_instr *index = nir_phi_instr_create(nir);
   nir_def_init(&index->instr, &index->def, 1, 32);
   nir_phi_instr_add_src(index, nir_loop_predecessor_block(loop), zero);
   nir_def *guard = edges[0]->condition.ssa;
   for (unsigned k = 1; k < n; ++k) {
      nir_def *take = nir_ieq_imm(&b, &index->def, k);
      guard = nir_bcsel(&b, take, edges[k]->condition.ssa, guard);
      for (unsigned j = 0; j < match[k].ninput; ++j) {
         struct remainder_input in = match[k].inputs[j];
         nir_src_rewrite(in.src, nir_bcsel(&b, take, in.full, in.src->ssa));
      }
   }
   nir_if *active = nir_push_if(&b, interior ? nir_ior(&b, interior, guard) : guard);
   nir_cf_list body;
   nir_cf_list_extract(&body, &edges[0]->then_list);
   b.cursor = nir_cf_reinsert(&body, b.cursor);
   nir_pop_if(&b, active);
   nir_def *next = nir_iadd_imm(&b, &index->def, 1);
   nir_break_if(&b, nir_ieq_imm(&b, next, n));
   nir_phi_instr_add_src(index, nir_loop_last_block(loop), next);
   nir_pop_loop(&b, loop);
   b.cursor = nir_before_block(nir_loop_first_block(loop));
   nir_builder_instr_insert(&b, &index->instr);
   for (unsigned k = 0; k < n; ++k)
      nir_cf_node_remove(&edges[k]->cf_node);
   return active;
}

/* Some exports contain another unrolled sequence, each ending in
 * a conditional scalar store. Split only on complete, closed regions. */
static bool
roll_components(nir_shader *nir, nir_if *active)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   nir_if *parts[8];
   unsigned n = 0;
   nir_block *first = nir_if_first_then_block(active);
   nir_block *p = first;
   b.cursor = nir_before_block(first);
   nir_def *yes = nir_imm_true(&b);
   nir_cursor begin = b.cursor;
   while (p != nir_if_last_then_block(active)) {
      nir_if *test = nir_block_get_following_if(p);
      if (!test)
         return false;
      p = nir_cf_node_as_block(nir_cf_node_next(&test->cf_node));
      nir_instr *end = nir_block_last_instr(nir_if_last_else_block(test));
      if (!end || end->type != nir_instr_type_intrinsic ||
          nir_instr_as_intrinsic(end)->intrinsic != nir_intrinsic_store_global_offset)
         continue;
      if (n == ARRAY_SIZE(parts) || (nir_block_first_instr(p) &&
          nir_block_first_instr(p)->type == nir_instr_type_phi))
         return false;
      nir_cf_list body;
      b.cursor = nir_cf_extract(&body, begin, nir_before_block(p));
      nir_if *part = parts[n++] = nir_push_if(&b, yes);
      b.cursor = nir_cf_reinsert(&body, b.cursor);
      nir_pop_if(&b, part);
      begin = b.cursor;
      p = nir_cf_node_as_block(nir_cf_node_next(&part->cf_node));
   }
   if (n < 3 || nir_block_first_instr(p))
      return false;
   nir_progress(true, impl, nir_metadata_none);
   nir_metadata_require(impl, nir_metadata_dominance | nir_metadata_block_index);
   return export_loop(nir, nir_if_first_then_block(active), parts, n, NULL) != NULL;
}

static bool
merge_exports(nir_shader *nir, nir_block *pre, nir_if *branch, nir_if **edges, unsigned n,
              bool single_group, bool fold_single_group)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   nir_metadata_require(impl, nir_metadata_dominance | nir_metadata_block_index);
   bool nested = false;
   unsigned loops = 0, cost = 0;
   for (nir_block *p = nir_if_first_then_block(edges[0]); p != nir_if_first_else_block(edges[0]);
        p = nir_block_cf_tree_next(p)) {
      loops += nir_block_get_following_loop(p) != NULL;
      nir_foreach_instr(i, p) {
         cost++;
         if (i->type == nir_instr_type_intrinsic &&
             nir_instr_as_intrinsic(i)->intrinsic == nir_intrinsic_store_global_offset &&
             p->cf_node.parent != &edges[0]->cf_node)
            nested = true;
      }
   }
   /* Leave cheap, straight-line vectors to the existing DAG merge. */
   if (!nested && loops < 4)
      return false;
   if (!export_inputs(&b, pre, branch))
      return false;
   /* Build the concatenation, so a skipped effect, a changed address
    * or even a different backedge rejects the whole transformation. */
   b.cursor = nir_before_cf_node(&branch->cf_node);
   nir_if *all = nir_push_if(&b, branch->condition.ssa);
   for (unsigned k = 0; k < n; ++k) {
      nir_cf_list body;
      nir_cf_list_extract(&body, &edges[k]->then_list);
      nir_cf_list_clone_and_reinsert(&body, &all->cf_node, nir_after_cf_list(&all->then_list), NULL);
      nir_cf_reinsert(&body, nir_before_cf_list(&edges[k]->then_list));
   }
   nir_pop_if(&b, all);
   nir_progress(true, impl, nir_metadata_none);
   nir_metadata_require(impl, nir_metadata_dominance | nir_metadata_block_index);
   struct remainder_match exact = {.exact = true};
   if (!export_same(pre, branch, all, &exact))
      return false;
   nir_cf_node_remove(&all->cf_node);
   /* Only roll large repeated guarded bodies for a single resident
    * group. Keep their components straight-line to avoid a second
    * loop and preserve dependencies between adjacent components. */
   if (single_group && (!fold_single_group || !nested || cost < 64)) {
      /* No second resident workgroup can hide the index selects and
       * backedges. Share the same proven sequence without rolling it.
       * The empty blocks between edges guarantee that every predicate
       * is available before the branch. Interior lanes execute all edges,
       * other lanes keep their own predicates and the original order. */
      b.cursor = nir_before_cf_node(&branch->cf_node);
      for (unsigned k = 0; k < n; ++k) {
         nir_def *guard = nir_ior(&b, branch->condition.ssa, edges[k]->condition.ssa);
         nir_src_rewrite(&edges[k]->condition, guard);
      }
      nir_cf_list body;
      nir_cf_list_extract(&body, &branch->else_list);
      nir_cf_reinsert(&body, nir_before_cf_node(&branch->cf_node));
   } else {
      nir_progress(true, impl, nir_metadata_none);
      nir_metadata_require(impl, nir_metadata_dominance | nir_metadata_block_index);
      nir_if *active = export_loop(nir, pre, edges, n, branch->condition.ssa);
      if (!active || (nested && !single_group && !roll_components(nir, active)))
         return false;
   }
   nir_cf_node_remove(&branch->cf_node);
   return nir_progress(true, impl, nir_metadata_none);
}

static bool
compact_exports(nir_shader *nir, unsigned shared_limit, bool fold_single_group)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_if *edges[8];
   bool candidate = false;
   nir_foreach_block(p, impl) {
      nir_if *branch = nir_block_get_following_if(p);
      if (branch && export_edges(branch, edges) >= 3) {
         candidate = true;
         break;
      }
   }
   if (!candidate)
      return false;
   nir_shader *copy = nir_shader_clone(NULL, nir);
   nir_lower_vars_to_ssa(copy);
   nir_opt_copy_prop(copy);
   nir_opt_dce(copy);
   nir_foreach_block(p, nir_shader_get_entrypoint(copy)) {
      nir_if *branch = nir_block_get_following_if(p);
      unsigned n = branch ? export_edges(branch, edges) : 0;
      if (n < 3)
         continue;
      /* Match ir3's 1 KiB shared allocation granularity. */
      bool single_group = ALIGN_POT(nir->info.shared_size, 1024) > shared_limit / 2;
      if (merge_exports(copy, p, branch, edges, n, single_group, fold_single_group)) {
         nir_validate_shader(copy, "merged exports");
         nir_shader_replace(nir, copy);
         return true;
      }
      break;
   }
   ralloc_free(copy);
   return false;
}
