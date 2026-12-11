/* SPDX-License-Identifier: MIT */
#include "ray_query.h"
#include "compiler.h"
#include "ir3/ir3_nir.h"
#include "nir_builder.h"

static bool
lower_address(nir_builder *b, nir_intrinsic_instr *rq,
              const struct piano_direct_air_abi *abi, struct ir3_driver_ubo *arguments,
              uint32_t *blas_slots, uint32_t *tlas_slots)
{
   nir_intrinsic_instr *load = nir_def_as_intrinsic_or_null(rq->src[1].ssa);
   if (!load || load->intrinsic != nir_intrinsic_load_vulkan_descriptor)
      return false;

   nir_intrinsic_instr *resource = nir_def_as_intrinsic_or_null(load->src[0].ssa);
   if (!resource || resource->intrinsic != nir_intrinsic_vulkan_resource_index ||
       nir_intrinsic_desc_type(resource) != nir_descriptor_type_acceleration_structure)
      return false;

   nir_scalar array_index = nir_scalar_resolved(resource->src[0].ssa, 0);
   if (!nir_scalar_is_const(array_index) || nir_scalar_as_uint(array_index))
      return false;

   uint32_t set = nir_intrinsic_desc_set(resource);
   uint32_t binding = nir_intrinsic_binding(resource);
   for (size_t i = 0; i < abi->rt_count; ++i) {
      const struct piano_direct_rt_slot *rt = &abi->rt_slots[i];
      if (rt->set != set || rt->binding != binding)
         continue;

      b->cursor = nir_before_instr(&rq->instr);
      nir_def *root_words = ir3_load_driver_ubo(b, 2, arguments, 0);
      nir_def *root = nir_pack_64_2x32(b, root_words);
      unsigned offset = (PIANO_ROOT_FIRST_SLOT + rt->slot) * PIANO_ROOT_ENTRY_BYTES;
      nir_def *address = nir_load_global(b, 1, 64, nir_iadd_imm(b, root, offset),
                                         .align_mul = PIANO_ROOT_ENTRY_BYTES,
                                         .access = ACCESS_NON_WRITEABLE);
      nir_src_rewrite(&rq->src[1], address);
      uint32_t *slots = rt->kind == PIANO_RT_BLAS ? blas_slots : tlas_slots;
      *slots |= 1u << rt->slot;
      return true;
   }
   return false;
}

bool
piano_direct_lower_ray_queries(nir_shader *nir, const struct piano_direct_air_abi *abi,
                               struct ir3_driver_ubo *arguments,
                               uint32_t *blas_slots, uint32_t *tlas_slots,
                               const char **error)
{
   bool found = false;
   nir_foreach_function_impl(impl, nir) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (!nir_intrinsic_is_ray_query(intr->intrinsic))
               continue;

            found = true;
            if (!abi || !abi->rt_count) {
               *error = "direct ray queries require the raytracing fuse and an AIR acceleration structure";
               return false;
            }
            if (intr->intrinsic == nir_intrinsic_rq_initialize &&
                !lower_address(&b, intr, abi, arguments, blas_slots, tlas_slots)) {
               *error = "ray query does not use a reflected acceleration structure slot";
               return false;
            }
         }
      }
      nir_progress(found, impl, nir_metadata_control_flow);
   }

   if (found) {
      NIR_PASS(_, nir, nir_opt_dce);
      NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_uniform, NULL);
      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
      NIR_PASS(_, nir, nir_opt_ray_queries);
      NIR_PASS(_, nir, nir_opt_ray_query_ranges);
      NIR_PASS(_, nir, tu_nir_lower_ray_queries);
      NIR_PASS(_, nir, nir_split_var_copies);
      NIR_PASS(_, nir, nir_lower_var_copies);
   }
   return true;
}
