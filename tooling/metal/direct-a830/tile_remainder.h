/* SPDX-License-Identifier: MIT */
#pragma once

#include "tile_votes.h"
#include "nir_control_flow.h"

/* A strip-mined loop sometimes repeats the entire nest after its last
 * workgroup vote to process a partial tile. Turn
 *   loop { H; if (last) break; A; latch; } B;
 * into
 *   loop { H; body(last ? inputs_B : inputs_A); if (last) break; latch; }
 * The vote is uniform across all participants. Thus the final iteration
 * executes exactly B, even on a zero-trip path. No speculation of memory,
 * changes to synchronization, or assumptions about the remainder size. */
struct remainder_input {
   nir_src *src;
   nir_def *full;
};

struct remainder_match {
   nir_block *header, *first, *tail, *latch;
   struct hash_table *map;
   nir_instr *extras[32];
   struct remainder_input inputs[64];
   unsigned nextra, ninput;
   /* For whole structured regions the successor is outside the match. */
   nir_block *exit;
   bool exact;
};

static bool
remainder_available(struct remainder_match *m, nir_def *v)
{
   if (nir_block_dominates(nir_def_block(v), m->header))
      return true;
   for (unsigned i = 0; i < m->nextra; ++i)
      if (nir_def_instr(v) == m->extras[i])
         return true;
   return false;
}

static bool
remainder_extra(struct remainder_match *m, nir_instr *i)
{
   if (m->nextra == ARRAY_SIZE(m->extras) || i->block->cf_node.parent != m->tail->cf_node.parent)
      return false;
   if (i->type == nir_instr_type_alu) {
      nir_alu_instr *a = nir_instr_as_alu(i);
      switch (a->op) {
      case nir_op_iadd: case nir_op_iand: case nir_op_ushr:
      case nir_op_ine: case nir_op_bcsel:
         break;
      default:
         return false;
      }
      for (unsigned k = 0; k < nir_op_infos[a->op].num_inputs; ++k)
         if (!remainder_available(m, a->src[k].src.ssa))
            return false;
   } else if (i->type != nir_instr_type_load_const) {
      return false;
   }
   m->extras[m->nextra++] = i;
   return true;
}

static bool
remainder_src(struct remainder_match *m, nir_src *a, nir_src *b, bool select)
{
   nir_def *x = a->ssa, *y = b->ssa;
   struct hash_entry *e = _mesa_hash_table_search(m->map, x);
   if (e)
      return e->data == y;
   if (x == y)
      return true;
   if (m->exit && nir_def_instr_type(x) == nir_instr_type_undef &&
       nir_def_instr_type(y) == nir_instr_type_undef && x->num_components == y->num_components &&
       x->bit_size == y->bit_size)
      return true;
   if (m->exact || !select || x->num_components != y->num_components ||
       (!m->exit && x->num_components != 1) ||
       x->bit_size != y->bit_size || !nir_block_dominates(nir_def_block(x), m->header) ||
       !remainder_available(m, y) || m->ninput == ARRAY_SIZE(m->inputs))
      return false;
   m->inputs[m->ninput++] = (struct remainder_input){b, x};
   return true;
}

static bool
remainder_instr(struct remainder_match *m, nir_instr *a, nir_instr *b)
{
   switch (a->type) {
   case nir_instr_type_load_const:
      return nir_instrs_equal(a, b);
   case nir_instr_type_alu: {
      nir_alu_instr *x = nir_instr_as_alu(a), *y = nir_instr_as_alu(b);
      if (x->op != y->op || x->fp_math_ctrl != y->fp_math_ctrl ||
          x->no_unsigned_wrap != y->no_unsigned_wrap || x->no_signed_wrap != y->no_signed_wrap)
         return false;
      for (unsigned k = 0; k < nir_op_infos[x->op].num_inputs; ++k)
         if (memcmp(x->src[k].swizzle, y->src[k].swizzle, nir_ssa_alu_instr_src_components(x, k)) ||
             !remainder_src(m, &x->src[k].src, &y->src[k].src, true))
            return false;
      return true;
   }
   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *x = nir_instr_as_intrinsic(a), *y = nir_instr_as_intrinsic(b);
      if (x->intrinsic != y->intrinsic || x->num_components != y->num_components ||
          memcmp(x->const_index, y->const_index, sizeof(x->const_index)))
         return false;
      for (unsigned k = 0; k < nir_intrinsic_infos[x->intrinsic].num_srcs; ++k)
         if (!remainder_src(m, &x->src[k], &y->src[k], false))
            return false;
      return true;
   }
   case nir_instr_type_deref: {
      nir_deref_instr *x = nir_instr_as_deref(a), *y = nir_instr_as_deref(b);
      if (x->deref_type != y->deref_type || x->type != y->type ||
          x->modes != nir_var_function_temp || y->modes != x->modes)
         return false;
      if (x->deref_type == nir_deref_type_var)
         return x->var == y->var;
      return x->deref_type == nir_deref_type_array && x->arr.in_bounds == y->arr.in_bounds &&
             remainder_src(m, &x->parent, &y->parent, false) &&
             remainder_src(m, &x->arr.index, &y->arr.index, false);
   }
   case nir_instr_type_phi: {
      nir_foreach_phi_src(x, nir_instr_as_phi(a)) {
         struct hash_entry *e = _mesa_hash_table_search(m->map, x->pred);
         if (!e)
            return false;
         nir_phi_src *y = nir_phi_get_src_from_block(nir_instr_as_phi(b), e->data);
         if (!remainder_src(m, &x->src, &y->src, true))
            return false;
      }
      return true;
   }
   case nir_instr_type_jump:
      return nir_instr_as_jump(a)->type == nir_jump_break &&
             nir_instr_as_jump(b)->type == nir_jump_break;
   default:
      return false;
   }
}

/* Pair every instruction and block before checking edges, including
 * backedges. Only extra pure, header-available tail parameters can skip
 * this pairing. A failed match never edits the shader. */
static bool
remainder_body(struct remainder_match *m, nir_block **end)
{
   nir_block *b = m->tail;
   for (nir_block *a = m->first; a != m->latch; a = nir_block_cf_tree_next(a)) {
      if (!b || b == m->exit || nir_block_num_preds(a) != nir_block_num_preds(b) ||
          !!nir_block_get_following_loop(a) != !!nir_block_get_following_loop(b) ||
          !!nir_block_get_following_if(a) != !!nir_block_get_following_if(b))
         return false;
      nir_loop *xloop = nir_block_get_following_loop(a);
      nir_loop *yloop = nir_block_get_following_loop(b);
      if (xloop && (nir_loop_has_continue_construct(xloop) || nir_loop_has_continue_construct(yloop) ||
                    nir_loop_successor_block(xloop)->index - a->index !=
                    nir_loop_successor_block(yloop)->index - b->index))
         return false;
      nir_if *xif = nir_block_get_following_if(a), *yif = nir_block_get_following_if(b);
      if (xif && (nir_if_last_then_block(xif)->index - a->index != nir_if_last_then_block(yif)->index - b->index ||
                  nir_if_last_else_block(xif)->index - a->index != nir_if_last_else_block(yif)->index - b->index))
         return false;
      _mesa_hash_table_insert(m->map, a, b);
      nir_instr *j = exec_list_is_empty(&b->instr_list) ? NULL : nir_block_first_instr(b);
      nir_foreach_instr(i, a) {
         while (j && (i->type != j->type || (i->type == nir_instr_type_alu &&
                nir_instr_as_alu(i)->op != nir_instr_as_alu(j)->op))) {
            if (m->exit || !remainder_extra(m, j))
               return false;
            j = nir_instr_next(j);
         }
         if (!j)
            return false;
         _mesa_hash_table_insert(m->map, i, j);
         nir_def *x = nir_instr_def(i), *y = nir_instr_def(j);
         if (!!x != !!y || (x && (x->num_components != y->num_components || x->bit_size != y->bit_size)))
            return false;
         if (x)
            _mesa_hash_table_insert(m->map, x, y);
         j = nir_instr_next(j);
      }
      for (; j; j = nir_instr_next(j))
         if (m->exit || !remainder_extra(m, j))
            return false;
      b = nir_block_cf_tree_next(b);
   }
   if (m->exit ? b != m->exit :
       (!b || b->cf_node.parent != m->tail->cf_node.parent || nir_block_num_preds(b) != 1))
      return false;
   if (!m->exit && nir_block_first_instr(b) && nir_block_first_instr(b)->type == nir_instr_type_phi)
      return false;
   *end = b;
   if (m->exit) {
      nir_block *x = nir_cf_node_as_block(nir_cf_node_next(m->latch->cf_node.parent));
      nir_block *y = nir_cf_node_as_block(nir_cf_node_next(b->cf_node.parent));
      _mesa_hash_table_insert(m->map, x, y);
   } else {
      _mesa_hash_table_insert(m->map, m->latch, b);
   }
   for (nir_block *a = m->first; a != m->latch; a = nir_block_cf_tree_next(a)) {
      b = _mesa_hash_table_search(m->map, a)->data;
      for (unsigned k = 0; k < 2; ++k) {
         if (!a->successors[k] && !b->successors[k])
            continue;
         if (!a->successors[k])
            return false;
         struct hash_entry *e = _mesa_hash_table_search(m->map, a->successors[k]);
         if (!e || e->data != b->successors[k])
            return false;
      }
      nir_if *branch = nir_block_get_following_if(a);
      if (branch && !remainder_src(m, &branch->condition,
                                  &nir_block_get_following_if(b)->condition, false))
         return false;
      nir_foreach_instr(i, a) {
         nir_instr *j = _mesa_hash_table_search(m->map, i)->data;
         if (!remainder_instr(m, i, j))
            return false;
      }
   }
   return true;
}

static bool
roll_tile_remainder(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   if (!impl->structured || nir->info.shared_size < 4)
      return false;
   nir_metadata_require(impl, nir_metadata_dominance | nir_metadata_block_index);
   foreach_list_typed(nir_cf_node, node, node, &impl->body) {
      if (node->type != nir_cf_node_loop)
         continue;
      nir_loop *loop = nir_cf_node_as_loop(node);
      nir_block *header = nir_loop_first_block(loop), *tail = nir_loop_successor_block(loop);
      nir_if *exit = nir_block_get_following_if(header);
      if (!exit || nir_block_num_preds(tail) != 1 || !nir_block_get_following_loop(tail) ||
          nir_if_first_then_block(exit) != nir_if_last_then_block(exit) ||
          nir_if_first_else_block(exit) != nir_if_last_else_block(exit) ||
          !exec_list_is_empty(&nir_if_first_else_block(exit)->instr_list) ||
          exec_list_length(&nir_if_first_then_block(exit)->instr_list) != 1)
         continue;
      nir_block *first = nir_cf_node_as_block(nir_cf_node_next(&exit->cf_node));
      if (!nir_block_get_following_loop(first) || nir_block_num_preds(first) != 1)
         continue;
      if ((nir_block_first_instr(first) && nir_block_first_instr(first)->type == nir_instr_type_phi) ||
          (nir_block_first_instr(tail) && nir_block_first_instr(tail)->type == nir_instr_type_phi) ||
          nir_block_num_preds(nir_loop_last_block(loop)) != 1)
         continue;
      bool uniform = false;
      nir_foreach_instr(i, header) {
         struct tile_vote vote;
         nir_def *init, *step;
         if (match_tile_vote(i, nir->info.shared_size, &vote) &&
             tile_vote_loop(header, &vote, &init, &step) == loop)
            uniform = true;
      }
      if (!uniform)
         continue;
      struct remainder_match m = {.header = header, .first = first, .tail = tail,
                                  .latch = nir_loop_last_block(loop),
                                  .map = _mesa_pointer_hash_table_create(NULL)};
      nir_block *end;
      if (!remainder_body(&m, &end)) {
         _mesa_hash_table_destroy(m.map, NULL);
         continue;
      }
      nir_builder builder = nir_builder_create(impl);
      for (unsigned k = 0; k < m.nextra; ++k)
         nir_instr_move(nir_after_block(header), m.extras[k]);
      builder.cursor = nir_after_block(header);
      for (unsigned k = 0; k < m.ninput; ++k) {
         struct remainder_input in = m.inputs[k];
         nir_src_rewrite(in.src, nir_bcsel(&builder, exit->condition.ssa, in.src->ssa, in.full));
      }
      for (nir_block *a = first; a != m.latch; a = nir_block_cf_tree_next(a)) {
         nir_foreach_instr(i, a) {
            nir_def *x = nir_instr_def(i);
            if (x)
               nir_def_rewrite_uses(x, _mesa_hash_table_search(m.map, x)->data);
         }
      }
      _mesa_hash_table_destroy(m.map, NULL);
      nir_cf_list body;
      nir_cf_extract(&body, nir_before_block(first), nir_before_block(m.latch));
      nir_cf_delete(&body);
      nir_cf_extract(&body, nir_before_block(tail), nir_before_block(end));
      nir_cf_reinsert(&body, nir_before_cf_node(&exit->cf_node));
      return nir_progress(true, impl, nir_metadata_none);
   }
   return false;
}

/* Guard elimination on the full trips would obscure the structural
 * match. Defer it for large kernels with multiple repeated nests. */
static bool
multiple_tile_remainders(nir_shader *nir)
{
   unsigned candidates = 0;
   foreach_list_typed(nir_cf_node, node, node, &nir_shader_get_entrypoint(nir)->body) {
      if (node->type != nir_cf_node_loop)
         continue;
      nir_loop *outer = nir_cf_node_as_loop(node);
      unsigned children = 0;
      foreach_list_typed(nir_cf_node, child, node, &outer->body)
         children += child->type == nir_cf_node_loop;
      if (children < 3)
         continue;
      nir_loop *tail = nir_block_get_following_loop(nir_loop_successor_block(outer));
      if (!tail)
         continue;
      unsigned nested = 0;
      foreach_list_typed(nir_cf_node, child, node, &tail->body)
         nested += child->type == nir_cf_node_loop;
      if (nested < children && ++candidates >= 2)
         return true;
   }
   return false;
}
