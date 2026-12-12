/* SPDX-License-Identifier: MIT */
#pragma once

#include "nir_builder.h"

/* All operands must be scalar. Comparing the raw SSA definitions of
 * vector ALU inputs would miss source swizzles. */
static nir_def *
tile_operand(nir_def *def, nir_op op, unsigned i)
{
   if (!def || !nir_def_is_alu(def) || nir_def_as_alu(def)->op != op)
      return NULL;
   nir_def *src = nir_def_as_alu(def)->src[i].src.ssa;
   return src->num_components == 1 ? src : NULL;
}

static bool
tile_literal(nir_def *def, uint32_t *value)
{
   if (!def || def->num_components != 1 || def->bit_size != 32 || !nir_def_is_const(def))
      return false;
   *value = nir_scalar_as_uint(nir_get_scalar(def, 0));
   return true;
}

/* Exactly one backedge. In particular, reject additional continues. */
static nir_loop *
tile_recurrence(nir_def *def, nir_def **initial, nir_def **step)
{
   if (!def || nir_def_instr_type(def) != nir_instr_type_phi)
      return NULL;
   nir_block *block = nir_def_instr(def)->block;
   if (block->cf_node.parent->type != nir_cf_node_loop)
      return NULL;
   nir_loop *loop = nir_cf_node_as_loop(block->cf_node.parent);
   if (block != nir_loop_first_block(loop) || nir_loop_has_continue_construct(loop))
      return NULL;
   *initial = *step = NULL;
   nir_foreach_phi_src(src, nir_def_as_phi(def)) {
      if (src->pred == nir_loop_last_block(loop))
         *step = src->src.ssa;
      else if (src->pred == nir_loop_predecessor_block(loop))
         *initial = src->src.ssa;
      else
         return NULL;
   }
   return *initial && *step ? loop : NULL;
}

/* Prove p => live. A nested loop may accumulate a completion bit with
 * OR and feed it back to the outer loop. Induct through its phis only
 * when live is invariant across that entire loop. */
static bool
tile_implies(nir_def *p, nir_def *live, nir_def **path, unsigned depth)
{
   if (p == live)
      return true;
   if (!p || depth == 10 || p->bit_size != 1 || p->num_components != 1)
      return false;
   if (nir_def_is_const(p))
      return !nir_scalar_as_bool(nir_get_scalar(p, 0));
   path[depth] = p;
   if (nir_def_is_alu(p)) {
      nir_op op = nir_def_as_alu(p)->op;
      if (op != nir_op_iand && op != nir_op_ior)
         return false;
      bool left = tile_implies(tile_operand(p, op, 0), live, path, depth + 1);
      if (left == (op == nir_op_iand))
         return left;
      return tile_implies(tile_operand(p, op, 1), live, path, depth + 1);
   }

   nir_def *initial, *step;
   nir_loop *loop = tile_recurrence(p, &initial, &step);
   if (!loop || !nir_block_dominates(nir_def_instr(live)->block, nir_loop_predecessor_block(loop)))
      return false;
   for (unsigned i = 0; i < depth; ++i)
      if (path[i] == p)
         return true;
   return tile_implies(initial, live, path, depth + 1) &&
          tile_implies(step, live, path, depth + 1);
}

/* Workgroup lockstep loops have a per-invocation active bit. They can
 * continue after an individual lane finishes. Prove only
 *
 *    live => i < count
 *
 * Initially live lanes start at zero. On the backedge live' requires
 * commit and !done. Commit implies live, selects the incremented value
 * and tests that same value for termination. Thus i+1 <= count, and
 * equality deactivates the lane. Inactive values remain unconstrained. */
static uint32_t
active_tile_max(nir_def *i, nir_def *live)
{
   nir_def *init, *update, *start, *again;
   nir_loop *loop = tile_recurrence(i, &init, &update);
   if (!loop || tile_recurrence(live, &start, &again) != loop)
      return UINT32_MAX;
   if (tile_operand(init, nir_op_bcsel, 0) == start)
      init = tile_operand(init, nir_op_bcsel, 1);
   uint32_t v;
   if (!tile_literal(init, &v) || v)
      return UINT32_MAX;
   nir_def *commit = tile_operand(update, nir_op_bcsel, 0);
   nir_def *next = tile_operand(update, nir_op_bcsel, 1);
   nir_def *path[10];
   if (!commit || !next || tile_operand(again, nir_op_iand, 0) != commit ||
       !tile_implies(commit, live, path, 0))
      return UINT32_MAX;
   nir_def *keep = tile_operand(again, nir_op_iand, 1);
   uint32_t count;
   /* A direct unsigned continuation bounds the next active value even
    * without a recognizable increment. */
   if (tile_operand(keep, nir_op_bcsel, 0) == commit) {
      nir_def *test = tile_operand(keep, nir_op_bcsel, 1);
      if (tile_operand(test, nir_op_ult, 0) == next &&
          tile_literal(tile_operand(test, nir_op_ult, 1), &count) && count)
         return count - 1;
   }
   nir_def *done = tile_operand(keep, nir_op_inot, 0);
   if (tile_operand(done, nir_op_bcsel, 0) != commit)
      return UINT32_MAX;
   nir_def *test = tile_operand(done, nir_op_bcsel, 1);
   if (tile_operand(test, nir_op_ieq, 0) != next ||
       !tile_literal(tile_operand(test, nir_op_ieq, 1), &count) || !count)
      return UINT32_MAX;
   nir_def *add = next;
   if (tile_operand(next, nir_op_iand, 0)) {
      if (!tile_literal(tile_operand(next, nir_op_iand, 1), &v) ||
          (v & (v + 1)) || count > v)
         return UINT32_MAX;
      add = tile_operand(next, nir_op_iand, 0);
   }
   if (!tile_literal(tile_operand(add, nir_op_iadd, 1), &v) || v != 1)
      return UINT32_MAX;
   nir_def *base = tile_operand(add, nir_op_iadd, 0);
   if (tile_operand(base, nir_op_bcsel, 0) == live)
      base = tile_operand(base, nir_op_bcsel, 1);
   return base == i ? count - 1 : UINT32_MAX;
}

/* Follow packed array indices inside the active arm only. A repeated
 * test of the same predicate can forward its earlier then-branch value. */
static uint32_t
guarded_tile_max(nir_def *def, nir_def *guard, unsigned depth)
{
   if (!def || !depth || def->bit_size != 32 || def->num_components != 1)
      return UINT32_MAX;
   if (nir_def_instr_type(def) == nir_instr_type_phi) {
      nir_cf_node *prev = nir_cf_node_prev(&nir_def_instr(def)->block->cf_node);
      if (prev && prev->type == nir_cf_node_if) {
         nir_if *branch = nir_cf_node_as_if(prev);
         if (branch->condition.ssa != guard)
            return UINT32_MAX;
         nir_foreach_phi_src(src, nir_def_as_phi(def)) {
            if (src->pred == nir_if_last_then_block(branch) &&
                nir_if_last_then_block(branch) == nir_if_first_then_block(branch))
               return guarded_tile_max(src->src.ssa, guard, depth - 1);
         }
      }
      return active_tile_max(def, guard);
   }
   if (!nir_def_is_alu(def))
      return UINT32_MAX;
   nir_op op = nir_def_as_alu(def)->op;
   if (op == nir_op_bcsel) {
      nir_def *live = tile_operand(def, op, 0), *path[10];
      if (!live || !tile_implies(guard, live, path, 0))
         return UINT32_MAX;
      return active_tile_max(tile_operand(def, op, 1), live);
   }
   if (op != nir_op_umin && op != nir_op_iand && op != nir_op_ishl && op != nir_op_ushr)
      return UINT32_MAX;
   uint32_t k;
   if (!tile_literal(tile_operand(def, op, 1), &k))
      return UINT32_MAX;
   uint32_t max = guarded_tile_max(tile_operand(def, op, 0), guard, depth - 1);
   if (max == UINT32_MAX)
      return max;
   if (op == nir_op_umin || op == nir_op_iand)
      return MIN2(max, k);
   if (k >= 32)
      return UINT32_MAX;
   if (op == nir_op_ushr)
      return max >> k;
   return max <= (UINT32_MAX >> k) ? max << k : UINT32_MAX;
}

static void
bound_active_tiles(nir_builder *b, struct util_dynarray *bounds)
{
   nir_metadata_require(b->impl, nir_metadata_dominance);
   nir_foreach_block(block, b->impl) {
      if (block->cf_node.parent->type != nir_cf_node_if)
         continue;
      nir_if *branch = nir_cf_node_as_if(block->cf_node.parent);
      if (block != nir_if_first_then_block(branch))
         continue;
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_deref)
            continue;
         nir_deref_instr *d = nir_instr_as_deref(instr);
         if (d->deref_type != nir_deref_type_array || d->modes != nir_var_function_temp ||
             !glsl_type_is_array(nir_deref_instr_parent(d)->type))
            continue;
         uint32_t max = guarded_tile_max(d->arr.index.ssa, branch->condition.ssa, 6);
         if (max == UINT32_MAX || max + 1 >= glsl_get_length(nir_deref_instr_parent(d)->type))
            continue;
         b->cursor = nir_before_instr(instr);
         nir_def *bound = nir_umin_imm(b, d->arr.index.ssa, max);
         nir_src_rewrite(&d->arr.index, bound);
         util_dynarray_append(bounds, bound);
      }
   }
}

/* A divergent split that has completed both sides reconstructs
 * its input mask. This can expose an outer completion recurrence. */
static bool
rejoin_tile_mask(nir_builder *b, nir_alu_instr *alu, void *unused)
{
   if (alu->op != nir_op_ior || alu->def.bit_size != 1 || alu->def.num_components != 1)
      return false;
   nir_def *a = tile_operand(&alu->def, nir_op_ior, 0);
   nir_def *c = tile_operand(&alu->def, nir_op_ior, 1);
   nir_def *mask = tile_operand(a, nir_op_iand, 0);
   nir_def *yes = tile_operand(a, nir_op_iand, 1);
   nir_def *no = tile_operand(c, nir_op_iand, 1);
   if (!mask || tile_operand(c, nir_op_iand, 0) != mask || !yes || !no ||
       (tile_operand(yes, nir_op_inot, 0) != no && tile_operand(no, nir_op_inot, 0) != yes))
      return false;
   nir_def_replace(&alu->def, mask);
   return true;
}

/* Prove live => fact by induction on loop backedges. Each recurrence
 * must carry the same fact across iterations. Remember subproofs only
 * within this query and discard all dependent results on failure. */
struct storage_query {
   nir_def *fact;
   nir_def *seen[512];
   unsigned count, budget;
};

static bool
storage_implies(struct storage_query *q, nir_def *p, unsigned depth)
{
   if (!p || depth == 128 || !q->budget || p->bit_size != 1 || p->num_components != 1)
      return false;
   --q->budget;
   if (p == q->fact)
      return true;
   if (nir_def_is_const(p))
      return !nir_scalar_as_bool(nir_get_scalar(p, 0));
   for (unsigned i = 0; i < q->count; ++i)
      if (q->seen[i] == p)
         return true;
   unsigned mark = q->count;
   if (mark == ARRAY_SIZE(q->seen))
      return false;
   q->seen[q->count++] = p;
   bool proved = false;
   if (nir_def_is_alu(p)) {
      nir_op op = nir_def_as_alu(p)->op;
      if (op == nir_op_iand || op == nir_op_ior) {
         proved = storage_implies(q, tile_operand(p, op, 0), depth + 1);
         if (proved != (op == nir_op_iand))
            proved = storage_implies(q, tile_operand(p, op, 1), depth + 1);
      }
   } else {
      nir_def *start, *step;
      nir_loop *loop = tile_recurrence(p, &start, &step);
      proved = loop && nir_block_dominates(nir_def_block(q->fact), nir_loop_predecessor_block(loop)) &&
               storage_implies(q, start, depth + 1) && storage_implies(q, step, depth + 1);
   }
   if (!proved)
      q->count = mark;
   return proved;
}

static bool
storage_active(nir_def *guard, nir_def *fact)
{
   struct storage_query q = { .fact = fact, .budget = 4096 };
   return guard && fact && (guard == fact || storage_implies(&q, guard, 0));
}
