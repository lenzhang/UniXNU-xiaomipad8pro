/* SPDX-License-Identifier: MIT */
#pragma once

#include "nir_builder.h"
#include "nir_control_flow.h"

/* Some tiled kernels duplicate a list of exports under an interior test,
 * then repeat each export under its own edge test. Compare their SSA
 * expressions, including the predicates of nested load diamonds. Only
 * immutable driver records and non-aliasing ISAM reads may be shared. */
struct output_match {
   struct hash_table *values;
   unsigned budget, depth;
   nir_if *branch;
};

static bool
output_descendant(nir_cf_node *node, nir_cf_node *parent)
{
   for (; node; node = node->parent)
      if (node == parent)
         return true;
   return false;
}

static bool output_equal(struct output_match *m, nir_def *a, nir_def *b);

static bool
same_output_value(struct output_match *m, nir_def *a, nir_def *b)
{
   if (m->depth >= 128)
      return false;
   ++m->depth;
   bool equal = output_equal(m, a, b);
   --m->depth;
   return equal;
}

static bool
output_equal(struct output_match *m, nir_def *a, nir_def *b)
{
   if (a == b)
      return true;
   if (a->bit_size != b->bit_size || a->num_components != b->num_components ||
       nir_def_instr_type(a) != nir_def_instr_type(b) || !m->budget)
      return false;
   if (nir_def_instr_type(a) != nir_instr_type_load_const &&
       (!output_descendant(&nir_def_block(a)->cf_node, &m->branch->cf_node) ||
        !output_descendant(&nir_def_block(b)->cf_node, &m->branch->cf_node)))
      return false;
   struct hash_entry *hit = _mesa_hash_table_search(m->values, b);
   if (hit && hit->data == a)
      return true;
   --m->budget;
   switch (nir_def_instr_type(a)) {
   case nir_instr_type_load_const:
      return nir_instrs_equal(nir_def_instr(a), nir_def_instr(b));
   case nir_instr_type_alu: {
      nir_alu_instr *x = nir_def_as_alu(a), *y = nir_def_as_alu(b);
      if (x->op != y->op || x->fp_math_ctrl != y->fp_math_ctrl ||
          x->no_unsigned_wrap != y->no_unsigned_wrap || x->no_signed_wrap != y->no_signed_wrap)
         return false;
      for (unsigned i = 0; i < nir_op_infos[x->op].num_inputs; ++i) {
         if (memcmp(x->src[i].swizzle, y->src[i].swizzle, nir_ssa_alu_instr_src_components(x, i)) ||
             !same_output_value(m, x->src[i].src.ssa, y->src[i].src.ssa))
            return false;
      }
      break;
   }
   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *x = nir_def_as_intrinsic(a), *y = nir_def_as_intrinsic(b);
      if (x->intrinsic != y->intrinsic ||
          (x->intrinsic != nir_intrinsic_load_ssbo && x->intrinsic != nir_intrinsic_load_ubo &&
           x->intrinsic != nir_intrinsic_bindless_resource_ir3) ||
          memcmp(x->const_index, y->const_index, sizeof(x->const_index)))
         return false;
      for (unsigned i = 0; i < nir_intrinsic_infos[x->intrinsic].num_srcs; ++i)
         if (!same_output_value(m, x->src[i].ssa, y->src[i].ssa))
            return false;
      break;
   }
   case nir_instr_type_phi: {
      nir_cf_node *p = nir_cf_node_prev(&nir_def_block(a)->cf_node);
      nir_cf_node *q = nir_cf_node_prev(&nir_def_block(b)->cf_node);
      if (!p || !q || p->type != nir_cf_node_if || q->type != nir_cf_node_if ||
          nir_block_num_preds(nir_def_block(a)) != 2 || nir_block_num_preds(nir_def_block(b)) != 2)
         return false;
      nir_if *x = nir_cf_node_as_if(p), *y = nir_cf_node_as_if(q);
      if (!same_output_value(m, x->condition.ssa, y->condition.ssa))
         return false;
      for (unsigned i = 0; i < 2; ++i) {
         nir_block *u = i ? nir_if_last_then_block(x) : nir_if_last_else_block(x);
         nir_block *v = i ? nir_if_last_then_block(y) : nir_if_last_else_block(y);
         if (!same_output_value(m, nir_phi_get_src_from_block(nir_def_as_phi(a), u)->src.ssa,
                                nir_phi_get_src_from_block(nir_def_as_phi(b), v)->src.ssa))
            return false;
      }
      break;
   }
   default:
      return false;
   }
   _mesa_hash_table_insert(m->values, b, a);
   return true;
}

struct output_list {
   nir_intrinsic_instr *store[64], *read[128];
   unsigned stores, reads;
};

/* Collect stores in program order. A nested branch may compute values
 * but may not condition an export or have any other side effect. */
static bool
collect_outputs(struct exec_list *list, struct output_list *out, unsigned depth)
{
   if (depth > 8)
      return false;
   foreach_list_typed(nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_if) {
         nir_if *branch = nir_cf_node_as_if(node);
         if (!collect_outputs(&branch->then_list, out, depth + 1) ||
             !collect_outputs(&branch->else_list, out, depth + 1))
            return false;
         continue;
      }
      if (node->type != nir_cf_node_block)
         return false;
      nir_foreach_instr(instr, nir_cf_node_as_block(node)) {
         if (instr->type == nir_instr_type_alu || instr->type == nir_instr_type_load_const ||
             instr->type == nir_instr_type_phi)
            continue;
         if (instr->type != nir_instr_type_intrinsic)
            return false;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         switch (intr->intrinsic) {
         case nir_intrinsic_load_ubo:
            if (!nir_src_is_const(intr->src[0]) || !nir_src_is_const(intr->src[1]) ||
                nir_intrinsic_access(intr))
               return false;
            break;
         case nir_intrinsic_bindless_resource_ir3:
            break;
         case nir_intrinsic_load_ssbo:
            if (nir_intrinsic_access(intr) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER) ||
                out->reads == ARRAY_SIZE(out->read))
               return false;
            out->read[out->reads++] = intr;
            break;
         case nir_intrinsic_store_global_offset:
            if (depth || nir_intrinsic_access(intr) || out->stores == ARRAY_SIZE(out->store))
               return false;
            out->store[out->stores++] = intr;
            break;
         default:
            return false;
         }
      }
   }
   return true;
}

static bool
same_output_path(struct output_match *m, nir_block *a, nir_block *b, unsigned depth)
{
   if (!depth)
      return false;
   if (a->cf_node.parent->type != nir_cf_node_if || b->cf_node.parent->type != nir_cf_node_if)
      return false;
   nir_if *x = nir_cf_node_as_if(a->cf_node.parent), *y = nir_cf_node_as_if(b->cf_node.parent);
   if (x == m->branch || y->cf_node.parent == &m->branch->cf_node)
      return x == m->branch && y->cf_node.parent == &m->branch->cf_node;
   return nir_block_dominates(nir_if_first_then_block(x), a) ==
          nir_block_dominates(nir_if_first_then_block(y), b) &&
          same_output_value(m, x->condition.ssa, y->condition.ssa) &&
          same_output_path(m, nir_cf_node_as_block(nir_cf_node_prev(&x->cf_node)),
                            nir_cf_node_as_block(nir_cf_node_prev(&y->cf_node)), depth - 1);
}

static bool
empty_output_block(nir_block *block)
{
   return !nir_block_first_instr(block);
}

static bool
merge_outputs(nir_builder *b, nir_if *branch, struct output_match *m)
{
   nir_block *slow = nir_if_first_else_block(branch);
   if (!empty_output_block(slow) || !nir_block_get_following_if(slow))
      return false;
   nir_block *after = nir_cf_node_as_block(nir_cf_node_next(&branch->cf_node));
   nir_instr *first = nir_block_first_instr(after);
   if (first && first->type == nir_instr_type_phi)
      return false;
   struct output_list fast = {0};
   if (!collect_outputs(&branch->then_list, &fast, 0) || !fast.stores)
      return false;
   nir_def *guards[64];
   unsigned count = 0;
   while (slow != nir_if_last_else_block(branch)) {
      nir_if *edge = nir_block_get_following_if(slow);
      if (!edge || nir_if_first_else_block(edge) != nir_if_last_else_block(edge) ||
          !empty_output_block(nir_if_first_else_block(edge)))
         return false;
      slow = nir_cf_node_as_block(nir_cf_node_next(&edge->cf_node));
      struct output_list path = {0};
      if (!empty_output_block(slow) || !collect_outputs(&edge->then_list, &path, 0) || !path.stores ||
          count + path.stores > fast.stores)
         return false;
      for (unsigned i = 0; i < path.stores; ++i) {
         nir_intrinsic_instr *x = fast.store[count], *y = path.store[i];
         if (x->num_components != y->num_components ||
             memcmp(x->const_index, y->const_index, sizeof(x->const_index)))
            return false;
         for (unsigned j = 0; j < 3; ++j)
            if (!same_output_value(m, x->src[j].ssa, y->src[j].ssa))
               return false;
         guards[count++] = edge->condition.ssa;
      }
      /* On the union of the edge predicates, every read on the
       * interior path must already execute under the same conditions. */
      for (unsigned i = 0; i < fast.reads; ++i) {
         bool found = false;
         for (unsigned j = 0; j < path.reads; ++j) {
            if (same_output_value(m, &fast.read[i]->def, &path.read[j]->def) &&
                same_output_path(m, fast.read[i]->instr.block, path.read[j]->instr.block, 10)) {
               found = true;
               break;
            }
         }
         if (!found)
            return false;
      }
   }
   if (count != fast.stores)
      return false;
   /* Identical nested load diamonds on the interior arm now dominate
    * the later uses. Reuse their results before eliminating dead code. */
   nir_def *prior[64];
   unsigned n = 0;
   foreach_list_typed(nir_cf_node, node, node, &branch->then_list) {
      if (node->type != nir_cf_node_block)
         continue;
      nir_foreach_phi(phi, nir_cf_node_as_block(node)) {
         unsigned i = 0;
         while (i < n && !same_output_value(m, prior[i], &phi->def))
            ++i;
         if (i < n)
            nir_def_rewrite_uses(&phi->def, prior[i]);
         else if (n < ARRAY_SIZE(prior))
            prior[n++] = &phi->def;
      }
   }
   b->cursor = nir_before_cf_node(&branch->cf_node);
   nir_def *last = NULL;
   nir_def *interior = branch->condition.ssa, *any = interior;
   for (unsigned i = 0; i < count; ++i) {
      if (guards[i] == last) {
         guards[i] = guards[i - 1];
         continue;
      }
      last = guards[i];
      guards[i] = nir_ior(b, interior, guards[i]);
      any = nir_ior(b, any, guards[i]);
   }
   nir_src_rewrite(&branch->condition, any);
   for (unsigned i = 0; i < count; ++i) {
      unsigned end = i;
      while (end + 1 < count && guards[end + 1] == guards[i] &&
             fast.store[end + 1]->instr.block == fast.store[i]->instr.block)
         ++end;
      nir_instr *store = &fast.store[end]->instr;
      b->cursor = nir_before_instr(store);
      nir_push_if(b, guards[i]);
      for (unsigned j = i; j <= end; ++j) {
         nir_instr_move(b->cursor, &fast.store[j]->instr);
         b->cursor = nir_after_instr(&fast.store[j]->instr);
      }
      i = end;
      nir_pop_if(b, NULL);
   }
   nir_cf_list discard;
   nir_cf_list_extract(&discard, &branch->else_list);
   nir_cf_delete(&discard);
   return true;
}

static bool
share_tile_outputs(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_metadata_require(impl, nir_metadata_dominance);
   nir_builder b = nir_builder_create(impl);
   nir_foreach_block(block, impl) {
      nir_if *branch = nir_block_get_following_if(block);
      if (!branch || !nir_block_get_following_if(nir_if_first_else_block(branch)))
         continue;
      struct output_match m = {_mesa_pointer_hash_table_create(NULL), 16384, 0, branch};
      bool changed = merge_outputs(&b, branch, &m);
      _mesa_hash_table_destroy(m.values, NULL);
      if (changed)
         return nir_progress(true, impl, nir_metadata_none);
   }
   return false;
}
