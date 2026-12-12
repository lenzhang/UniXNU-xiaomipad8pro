/* SPDX-License-Identifier: MIT */
#pragma once

#include "nir_builder.h"
#include "compiler.h"

/* Identify the exact predicate group[d] == num_groups[d] - 1. Pick a
 * single axis per program. Leave every other comparison untouched. */
struct grid_partition {
   enum piano_grid_part part;
   unsigned axis_plus_one;
};

static bool
fold_last_group(nir_builder *b, nir_alu_instr *alu, void *data)
{
   struct grid_partition *p = data;
   if (alu->op != nir_op_ieq || alu->def.num_components != 1 || alu->def.bit_size != 1)
      return false;
   nir_scalar v = nir_get_scalar(&alu->def, 0);
   nir_scalar id = nir_scalar_chase_alu_src(v, 0);
   nir_scalar last = nir_scalar_chase_alu_src(v, 1);
   if (!nir_scalar_is_intrinsic(id) ||
       nir_scalar_intrinsic_op(id) != nir_intrinsic_load_workgroup_id ||
       id.def->bit_size != 32 || id.comp >= 3 ||
       !nir_scalar_is_alu(last) || nir_scalar_alu_op(last) != nir_op_iadd)
      return false;
   nir_scalar size = nir_scalar_chase_alu_src(last, 0);
   nir_scalar offset = nir_scalar_chase_alu_src(last, 1);
   if (!nir_scalar_is_intrinsic(size) ||
       nir_scalar_intrinsic_op(size) != nir_intrinsic_load_num_workgroups ||
       size.comp != id.comp || !nir_scalar_is_const(offset) ||
       nir_scalar_as_uint(offset) != UINT32_MAX)
      return false;
   if (!p->axis_plus_one)
      p->axis_plus_one = id.comp + 1;
   if (p->part == PIANO_GRID_WHOLE || p->axis_plus_one != id.comp + 1u)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def_rewrite_uses(&alu->def, nir_imm_bool(b, p->part == PIANO_GRID_LAST));
   return true;
}

/* The driver UBO always describes the logical dispatch. The last slab
 * launches at hardware ID zero. Restore its logical coordinate everywhere,
 * including the expressions implementing GlobalInvocationId. */
static bool
restore_last_group(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_workgroup_id)
      return false;
   const struct grid_partition *p = data;
   unsigned axis = p->axis_plus_one - 1;
   b->cursor = nir_after_instr(&intr->instr);
   nir_def *n = nir_channel(b, nir_load_num_workgroups(b), axis);
   nir_def *id = nir_vector_insert_imm(b, &intr->def, nir_iadd_imm(b, n, -1), axis);
   nir_def_rewrite_uses_after(&intr->def, id);
   return true;
}

static unsigned
partition_grid(nir_shader *nir, enum piano_grid_part part)
{
   /* Only partition after lowering all derived invocation IDs. Decline
    * device-wide atomics and other cross-workgroup synchronization. */
   nir_foreach_block(block, nir_shader_get_entrypoint(nir)) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         switch (intr->intrinsic) {
         case nir_intrinsic_load_workgroup_id:
            if (intr->def.num_components != 3 || intr->def.bit_size != 32)
               return 0;
            break;
         case nir_intrinsic_barrier:
            if (nir_intrinsic_memory_scope(intr) > SCOPE_WORKGROUP ||
                nir_intrinsic_execution_scope(intr) > SCOPE_WORKGROUP)
               return 0;
            break;
         case nir_intrinsic_load_global_size:
         case nir_intrinsic_load_global_invocation_id:
         case nir_intrinsic_load_global_invocation_index:
         case nir_intrinsic_load_workgroup_index:
         case nir_intrinsic_global_atomic:
         case nir_intrinsic_global_atomic_swap:
         case nir_intrinsic_ssbo_atomic:
         case nir_intrinsic_ssbo_atomic_swap:
            return 0;
         default:
            break;
         }
      }
   }
   struct grid_partition p = { .part = part };
   nir_shader_alu_pass(nir, fold_last_group, nir_metadata_control_flow, &p);
   if (p.axis_plus_one && part == PIANO_GRID_LAST)
      nir_shader_intrinsics_pass(nir, restore_last_group, nir_metadata_control_flow, &p);
   return p.axis_plus_one;
}
