/* SPDX-License-Identifier: MIT */
#pragma once

#include "nir_builder.h"
#include "nir_constant_expressions.h"

/* MLX counts over a tile in shorts. The translator holds a short in 32 bits, so the counter steps by
 * (i + 1) & 0xffff or by (i << 16) + (8 << 16) >> 16, and NIR's loop analysis, which knows a counter by its
 * plain addition, finds no count: a loop that asks to be unrolled is kept, and its products share nothing.
 *
 * Run such a counter here. Where it starts at a constant and both its step and the loop's one exit depend
 * on nothing else, the turn it leaves on is a fact, whatever the step wraps. */

/* A loop of more turns is not one over a tile. */
#define TILE_TURNS 256

/* The value of `s` on a turn that `counter` starts at `at`. */
static bool
turn_value(nir_scalar s, const nir_def *counter, nir_const_value at, unsigned execution_mode, unsigned depth,
           nir_const_value *value)
{
   if (s.def == counter) {
      *value = at;
      return true;
   }
   if (nir_scalar_is_const(s)) {
      *value = nir_scalar_as_const_value(s);
      return true;
   }
   if (!depth || !nir_scalar_is_alu(s))
      return false;
   const nir_op op = nir_scalar_alu_op(s);
   const nir_op_info *info = &nir_op_infos[op];
   if (info->output_size || info->num_inputs > NIR_ALU_MAX_INPUTS)
      return false;
   nir_const_value in[NIR_ALU_MAX_INPUTS], *src[NIR_ALU_MAX_INPUTS];
   unsigned bits = nir_alu_type_get_type_size(info->output_type) ? 0 : s.def->bit_size;
   for (unsigned i = 0; i < info->num_inputs; ++i) {
      if (info->input_sizes[i])
         return false;
      const nir_scalar from = nir_scalar_chase_alu_src(s, i);
      if (!turn_value(from, counter, at, execution_mode, depth - 1, &in[i]))
         return false;
      if (!bits && !nir_alu_type_get_type_size(info->input_types[i]))
         bits = from.def->bit_size;
      src[i] = &in[i];
   }
   uint16_t poison = 0;
   memset(value, 0, sizeof(*value));
   nir_eval_const_opcode(op, value, &poison, 1, bits ? bits : 32, src, execution_mode);
   return !poison;
}

/* The turn, from 0, on which `term` ends the loop. */
static bool
last_turn(nir_loop *loop, nir_loop_terminator *term, unsigned execution_mode, unsigned *turn)
{
   nir_block *header = nir_loop_first_block(loop), *before = nir_loop_predecessor_block(loop);
   nir_foreach_phi(phi, header) {
      if (phi->def.num_components != 1 || exec_list_length(&phi->srcs) != 2)
         continue;
      nir_scalar start = {0}, next = {0};
      nir_foreach_phi_src(src, phi)
         *(src->pred == before ? &start : &next) = nir_get_scalar(src->src.ssa, 0);
      if (!start.def || !next.def || !nir_scalar_is_const(start))
         continue;
      nir_const_value at = nir_scalar_as_const_value(start), leaves;
      for (unsigned i = 0; i <= TILE_TURNS; ++i) {
         if (!turn_value(nir_get_scalar(term->nif->condition.ssa, 0), &phi->def, at, execution_mode, 16, &leaves))
            break;
         if (leaves.b != term->continue_from_then) {
            *turn = i;
            return true;
         }
         nir_const_value then;
         if (!turn_value(next, &phi->def, at, execution_mode, 16, &then))
            break;
         at = then;
      }
   }
   return false;
}

static bool
count_loop_turns(nir_builder *b, nir_loop *loop)
{
   nir_loop_info *info = loop->info;
   unsigned turn;
   if (loop->control != nir_loop_control_unroll || info->complex_loop || info->limiting_terminator ||
       nir_loop_has_continue_construct(loop) || !list_is_singular(&info->loop_terminator_list))
      return false;
   /* One way round, past the exit or from its other arm. */
   nir_block *header = nir_loop_first_block(loop), *before = nir_loop_predecessor_block(loop), *latch = NULL;
   if (nir_block_num_preds(header) != 2)
      return false;
   nir_foreach_pred(pred, header)
      latch = pred == before ? latch : pred;
   nir_loop_terminator *term = list_first_entry(&info->loop_terminator_list, nir_loop_terminator, loop_terminator_link);
   if (!last_turn(loop, term, b->shader->info.float_controls_execution_mode, &turn))
      return false;

   /* The exit asks a plain count instead; the loop's own counter goes on as it was. */
   nir_phi_instr *count = nir_phi_instr_create(b->shader);
   nir_def_init(&count->instr, &count->def, 1, 32);
   b->cursor = nir_before_cf_node(&loop->cf_node);
   nir_phi_instr_add_src(count, before, nir_imm_int(b, 0));
   b->cursor = nir_before_cf_node(&term->nif->cf_node);
   nir_def *leaves = nir_uge_imm(b, &count->def, turn);
   nir_src_rewrite(&term->nif->condition, term->continue_from_then ? nir_inot(b, leaves) : leaves);
   b->cursor = nir_after_block_before_jump(latch);
   nir_phi_instr_add_src(count, latch, nir_iadd_imm(b, &count->def, 1));
   b->cursor = nir_before_block(header);
   nir_builder_instr_insert(b, &count->instr); /* links the sources it has by now */
   return true;
}

/* The loops inside one another in `list`, at the deepest. */
static unsigned
loop_nest(struct exec_list *list)
{
   unsigned depth = 0;
   foreach_list_typed(nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);
         depth = MAX3(depth, loop_nest(&nif->then_list), loop_nest(&nif->else_list));
      } else if (node->type == nir_cf_node_loop) {
         depth = MAX2(depth, 1 + loop_nest(&nir_cf_node_as_loop(node)->body));
      }
   }
   return depth;
}

struct tile_turns {
   nir_builder b;
   bool keep_steps; /* in: a loop over whole tiles, rows and columns inside it, stays a loop */
   bool steps;      /* out: there is one that asks to be unrolled, and whose turns are counted here */
};

static bool
count_turns_in(struct tile_turns *turns, struct exec_list *list)
{
   bool progress = false;
   foreach_list_typed(nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);
         progress |= count_turns_in(turns, &nif->then_list);
         progress |= count_turns_in(turns, &nif->else_list);
      } else if (node->type == nir_cf_node_loop) {
         nir_loop *loop = nir_cf_node_as_loop(node);
         const bool steps = loop_nest(&loop->body) >= 2;
         progress |= count_turns_in(turns, &loop->body);
         if (!count_loop_turns(&turns->b, loop))
            continue;
         progress = true;
         turns->steps |= steps;
         if (steps && turns->keep_steps)
            loop->control = nir_loop_control_dont_unroll;
      }
   }
   return progress;
}

/* State the count of every loop that asks to be unrolled and whose exit only running it tells. */
static bool
count_tile_turns(nir_shader *nir, bool keep_steps, bool *steps)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_metadata_require(impl, nir_metadata_loop_analysis, nir_var_all, (int)true);
   struct tile_turns turns = { .b = nir_builder_create(impl), .keep_steps = keep_steps };
   const bool progress = nir_progress(count_turns_in(&turns, &impl->body), impl, nir_metadata_control_flow);
   *steps = turns.steps;
   return progress;
}
