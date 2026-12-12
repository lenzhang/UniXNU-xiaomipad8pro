/* SPDX-License-Identifier: MIT */
#pragma once

#include "tile_predicates.h"

/* The inactive value of a lane-local select may circulate around one
 * or more loops just to feed the same inactive operand. Trace all uses.
 * A path is dead when it terminates at that operand or is masked before
 * it can affect control flow, memory, or another lane. */
struct tile_use {
   nir_def *value;
   bool current;
};

static bool
masked_tile_uses(nir_alu_instr *select)
{
   nir_def *live = select->src[0].src.ssa;
   struct tile_use work[64] = {{&select->def, true}};
   unsigned count = 1, budget = 256;
   for (unsigned i = 0; i < count; ++i) {
      nir_foreach_use_including_if(src, work[i].value) {
         if (!budget--)
            return false;
         if (src == &select->src[2].src)
            continue;
         if (nir_src_is_if(src))
            return false;
         nir_instr *use = nir_src_use_instr(src);
         bool current = work[i].current;
         nir_def *path[10];
         if (use->type == nir_instr_type_phi) {
            /* Across a loop header the guard may have a new value.
             * Still follow the feedback cycle, without assuming a mask. */
            nir_cf_node *parent = use->block->cf_node.parent;
            if (parent->type == nir_cf_node_loop &&
                use->block == nir_loop_first_block(nir_cf_node_as_loop(parent)) &&
                !nir_block_dominates(nir_def_block(live),
                                     nir_loop_predecessor_block(nir_cf_node_as_loop(parent))))
               current = false;
         } else if (current) {
            /* Every unmasked computation on this path must be lane-local.
             * Stop at the first proven mask. In particular, a shuffle or
             * collective cannot propagate an inactive value past it. */
            nir_cf_node *parent = use->block->cf_node.parent;
            bool guarded = false;
            while (parent->type == nir_cf_node_if) {
               nir_if *branch = nir_cf_node_as_if(parent);
               if (nir_block_dominates(nir_if_first_then_block(branch), use->block) &&
                   tile_implies(branch->condition.ssa, live, path, 0)) {
                  guarded = true;
                  break;
               }
               parent = parent->parent;
            }
            if (guarded)
               continue;
            if (use->type != nir_instr_type_alu)
               return false;
            nir_alu_instr *alu = nir_instr_as_alu(use);
            if (alu->op == nir_op_iand && alu->def.bit_size == 1 &&
                alu->def.num_components == 1 &&
                tile_implies(tile_operand(&alu->def, alu->op, src == &alu->src[0].src ? 1 : 0),
                             live, path, 0))
               continue;
            if (alu->op == nir_op_bcsel && src == &alu->src[1].src &&
                tile_implies(tile_operand(&alu->def, alu->op, 0), live, path, 0))
               continue;
         } else {
            return false;
         }
         nir_def *next = nir_instr_def(use);
         unsigned j = 0;
         while (j < count && (work[j].value != next || work[j].current != current))
            ++j;
         if (j == count) {
            if (count == ARRAY_SIZE(work))
               return false;
            work[count++] = (struct tile_use){next, current};
         }
      }
   }
   return true;
}

static bool
drop_inactive_tiles(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   if (!impl->structured)
      return false;
   nir_metadata_require(impl, nir_metadata_dominance);
   bool progress = false;
   nir_foreach_block_reverse(block, impl) {
      nir_foreach_instr_reverse_safe(instr, block) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         nir_def *active = tile_operand(&alu->def, nir_op_bcsel, 1);
         nir_def *old = tile_operand(&alu->def, nir_op_bcsel, 2);
         if (!active || !old || alu->def.num_components != 1 ||
             alu->src[0].src.ssa->num_components != 1 ||
             nir_def_instr_type(old) != nir_instr_type_phi || !masked_tile_uses(alu))
            continue;
         nir_def_replace(&alu->def, active);
         progress = true;
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}
