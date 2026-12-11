/* SPDX-License-Identifier: MIT */
#include "compiler.h"
#include "PianoGpuInputs.h"

#include "compiler/glsl_types.h"
#include "compiler/spirv/nir_spirv.h"
#include "compiler/spirv/spirv.h"
#include "freedreno_dev_info.h"
#include "adreno_common.xml.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_nir.h"
#include "ir3/ir3_shader.h"
#include "nir_builder.h"
#include "util/ralloc.h"

struct storage_lowering {
   uint32_t bindings;
   struct ir3_driver_ubo arguments;
   bool unsupported;
};

static bool
logical_spirv(const uint32_t *words, size_t count)
{
   if (!words || count < 5 || words[0] != SpvMagicNumber)
      return false;

   bool logical = false;
   for (size_t i = 5; i < count;) {
      unsigned length = words[i] >> 16;
      unsigned op = words[i] & 0xffff;
      if (!length || length > count - i)
         return false;
      if (op == SpvOpMemoryModel) {
         if (length != 3 || words[i + 1] != SpvAddressingModelLogical)
            return false;
         logical = true;
      }
      i += length;
   }
   return logical;
}

/* VTN calls these three intrinsics "Vulkan" because of the SPIR-V
 * environment, but their values are just NIR SSA. Replace set-0 scalar SSBO
 * bindings with a compile-time slot, followed by a zero byte offset. */
static bool
lower_resource(nir_builder *b, nir_intrinsic_instr *intr, void *state)
{
   struct storage_lowering *lowering = state;
   switch (intr->intrinsic) {
   case nir_intrinsic_vulkan_resource_index: {
      uint32_t binding = nir_intrinsic_binding(intr);
      nir_scalar index = nir_scalar_resolved(intr->src[0].ssa, 0);
      if (nir_intrinsic_desc_type(intr) != nir_descriptor_type_storage_buffer ||
          nir_intrinsic_desc_set(intr) != 0 || binding >= PIANO_DIRECT_BINDINGS ||
          !nir_scalar_is_const(index) || nir_scalar_as_uint(index) != 0) {
         lowering->unsupported = true;
         return false;
      }
      b->cursor = nir_before_instr(&intr->instr);
      nir_def_replace(&intr->def, nir_imm_ivec3(b, binding, 0, 0));
      return true;
   }
   case nir_intrinsic_load_vulkan_descriptor:
      nir_def_replace(&intr->def, intr->src[0].ssa);
      return true;
   case nir_intrinsic_vulkan_resource_reindex:
      lowering->unsupported = true;
      return false;
   default:
      return false;
   }
}

/* One vec4 in the CS argument UBO per binding: { IOVA.lo, IOVA.hi, bytes, 0 }.
 * Check the entire access before adding the offset to the 64-bit base. In
 * particular, offset + width - 1 is not safe as a 32-bit bounds check. */
static bool
lower_storage(nir_builder *b, nir_intrinsic_instr *intr, void *state)
{
   struct storage_lowering *lowering = state;
   const bool store = intr->intrinsic == nir_intrinsic_store_ssbo;
   const bool size_query = intr->intrinsic == nir_intrinsic_get_ssbo_size;
   if (!store && !size_query && intr->intrinsic != nir_intrinsic_load_ssbo) {
      if (intr->intrinsic == nir_intrinsic_ssbo_atomic ||
          intr->intrinsic == nir_intrinsic_ssbo_atomic_swap)
         lowering->unsupported = true;
      return false;
   }

   nir_scalar index = nir_scalar_resolved(intr->src[store ? 1 : 0].ssa, 0);
   if (!nir_scalar_is_const(index) || nir_scalar_as_uint(index) >= PIANO_DIRECT_BINDINGS) {
      lowering->unsupported = true;
      return false;
   }

   uint32_t binding = nir_scalar_as_uint(index);
   lowering->bindings |= 1u << binding;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *record = ir3_load_driver_ubo(b, 4, &lowering->arguments, binding * 4);
   nir_def *size = nir_channel(b, record, 2);
   if (size_query) {
      nir_def_replace(&intr->def, size);
      return true;
   }

   nir_def *value = store ? intr->src[0].ssa : &intr->def;
   unsigned width = value->num_components * MAX2(value->bit_size, 8) / 8;
   nir_def *offset = nir_ishl_imm(b, intr->src[store ? 2 : 1].ssa,
                                nir_intrinsic_offset_shift(intr));
   nir_def *in_bounds = nir_iand(b, nir_uge_imm(b, size, width),
                               nir_uge(b, nir_iadd_imm(b, size, -(int)width), offset));
   nir_push_if(b, in_bounds);
   nir_def *base = nir_pack_64_2x32(b, nir_trim_vector(b, record, 2));
   nir_def *address = nir_iadd(b, base, nir_u2u64(b, offset));
   nir_def *loaded = NULL;
   if (store) {
      nir_store_global(b, value, address,
                       .align_mul = nir_intrinsic_align_mul(intr),
                       .align_offset = nir_intrinsic_align_offset(intr),
                       .write_mask = nir_intrinsic_write_mask(intr),
                       .access = nir_intrinsic_access(intr));
   } else {
      nir_def *load = nir_load_global(b, value->num_components, value->bit_size, address,
                                     .align_mul = nir_intrinsic_align_mul(intr),
                                     .align_offset = nir_intrinsic_align_offset(intr),
                                     .access = nir_intrinsic_access(intr) &
                                               ~(ACCESS_CAN_SPECULATE | ACCESS_CAN_REORDER));
      nir_push_else(b, NULL);
      loaded = nir_imm_zero(b, value->num_components, value->bit_size);
      nir_pop_if(b, NULL);
      loaded = nir_if_phi(b, load, loaded);
   }
   if (store)
      nir_pop_if(b, NULL);
   if (loaded)
      nir_def_replace(&intr->def, loaded);
   else
      nir_instr_remove(&intr->instr);
   return true;
}

static void
shared_type_info(const struct glsl_type *type, unsigned *size, unsigned *align)
{
   *align = glsl_type_is_boolean(type) ? 4 : glsl_get_bit_size(type) / 8;
   *size = *align * glsl_get_vector_elements(type);
}

static bool
supported_variables(const nir_shader *nir)
{
   nir_foreach_variable_in_shader(var, nir) {
      switch (var->data.mode) {
      case nir_var_mem_ssbo:
         /* Arrays of buffers require dynamic binding resolution. An array
          * inside a buffer block is ordinary buffer data. */
         if (glsl_type_is_array(var->type))
            return false;
         break;
      case nir_var_mem_shared:
      case nir_var_system_value:
      case nir_var_shader_temp:
      case nir_var_mem_constant:
         break;
      default:
         return false;
      }
   }
   return true;
}

int
piano_direct_compile(uint32_t chip_id, uint64_t uche_trap,
                     const uint32_t *words, size_t count, const char *entry,
                     struct piano_direct_shader *out, const char **error)
{
   *out = (struct piano_direct_shader){0};
   *error = "expected a logical-addressing compute SPIR-V module";
   if (!logical_spirv(words, count))
      return -1;

   const struct fd_dev_id id = { .chip_id = chip_id };
   const struct fd_dev_info info = fd_dev_info(&id);
   if (chip_id != PIANO_GPU_CHIP_ID || info.chip != A8XX) {
      *error = "the compiler target must match the PianoA830";
      return -1;
   }

   glsl_type_singleton_init_or_ref();
   const struct ir3_compiler_options compiler_options = {
      .push_ubo_with_preamble = info.props.load_shader_consts_via_preamble,
      .disable_cache = true,
      .bindless_fb_read_descriptor = -1,
      .bindless_fb_read_slot = -1,
      .storage_16bit = info.props.storage_16bit,
      .storage_8bit = info.props.storage_8bit,
      .uche_trap_base = uche_trap,
   };
   struct ir3_compiler *compiler = ir3_compiler_create(NULL, &id, &info, &compiler_options);
   const struct spirv_to_nir_options spirv_options = {
      .environment = NIR_SPIRV_VULKAN,
      .ssbo_addr_format = nir_address_format_vec2_index_32bit_offset,
      .ubo_addr_format = nir_address_format_vec2_index_32bit_offset,
      .phys_ssbo_addr_format = nir_address_format_64bit_global,
      .shared_addr_format = nir_address_format_32bit_offset,
      .min_ssbo_alignment = 4,
   };
   nir_shader *nir = spirv_to_nir(words, count, NULL, MESA_SHADER_COMPUTE, entry,
                                  &spirv_options, ir3_get_compiler_options(compiler));
   struct ir3_shader *shader = NULL;
   struct ir3_shader_variant *v = NULL;
   int result = -1;
   *error = "SPIR-V import failed";
   if (!nir)
      goto done;

   NIR_PASS(_, nir, nir_lower_variable_initializers, nir_var_function_temp);
   NIR_PASS(_, nir, nir_lower_returns);
   NIR_PASS(_, nir, nir_inline_functions);
   NIR_PASS(_, nir, nir_opt_copy_prop);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_opt_deref);
   nir_remove_non_cmat_call_entrypoints(nir);
   NIR_PASS(_, nir, nir_lower_variable_initializers, nir_var_all);
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_split_var_copies);
   NIR_PASS(_, nir, nir_lower_var_copies);
   NIR_PASS(_, nir, nir_lower_system_values);

   *error = "supported resources are set-0 scalar storage buffers and workgroup memory";
   if (!supported_variables(nir))
      goto done;

   struct storage_lowering lowering = {
      .arguments = { .idx = PIANO_DIRECT_ARGUMENT_UBO },
   };
   /* IR3 reserves slot 0. Slot 1 is the native argument table and internal
    * driver-parameter/constant-data UBOs are allocated beyond it. */
   nir->info.num_ubos = PIANO_DIRECT_ARGUMENT_UBO + 1;
   nir_shader_intrinsics_pass(nir, lower_resource, nir_metadata_control_flow, &lowering);
   if (lowering.unsupported)
      goto done;

   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ssbo,
            nir_address_format_vec2_index_32bit_offset);
   NIR_PASS(_, nir, nir_opt_copy_prop);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   nir_shader_intrinsics_pass(nir, lower_storage, nir_metadata_none, &lowering);
   if (lowering.unsupported)
      goto done;

   /* The original bindings no longer back any NIR variable access.
    * Remove their declarations before ir3 sizes its SSBO analysis tables. */
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_mem_ssbo, NULL);
   nir_foreach_variable_with_modes(var, nir, nir_var_mem_ssbo) {
      lowering.unsupported = true;
      break;
   }
   if (lowering.unsupported)
      goto done;
   nir->info.num_ssbos = 0;

   NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared, shared_type_info);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared, nir_address_format_32bit_offset);
   const struct nir_lower_compute_system_values_options sysvals = {0};
   NIR_PASS(_, nir, nir_lower_compute_system_values, &sysvals);

   const uint16_t *local = nir->info.workgroup_size;
   *error = "workgroup dimensions or shared memory exceed A830 limits";
   if (nir->info.workgroup_size_variable || !local[0] || !local[1] || !local[2] ||
       (uint64_t)local[0] * local[1] * local[2] > compiler->max_variable_workgroup_size ||
       nir->info.shared_size > info.cs_shared_mem_size)
      goto done;

   if (lowering.bindings)
      ir3_update_driver_ubo(nir, &lowering.arguments, "piano_direct_arguments");
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

   struct ir3_shader_options options = {
      .api_wavesize = IR3_SINGLE_ONLY,
      .real_wavesize = IR3_SINGLE_ONLY,
   };
   ir3_finalize_nir(compiler, &options.nir_options, nir);
   shader = ir3_shader_from_nir(compiler, nir, &options);
   nir = NULL; /* owned by shader */
   const struct ir3_shader_key key = {0};
   v = ir3_shader_create_variant(shader, &key, false);
   *error = "ir3 compilation or assembly failed";
   if (!v || !v->bin || !v->info.size)
      goto done;

   const struct ir3_const_state *cs = ir3_const_state(v);
   *error = "ir3 variant requires unsupported resources or private memory";
   if (v->pvtmem_size || v->num_samp || ir3_shader_num_uavs(v) ||
       v->bindless_ubo || v->bindless_tex || v->bindless_ibo ||
       cs->driver_params_ubo.size > 16 || v->info.subgroup_size != info.threadsize_base)
      goto done;

   *error = "shader binary allocation failed";
   out->binary = malloc(v->info.size);
   if (!out->binary)
      goto done;
   memcpy(out->binary, v->bin, v->info.size);
   out->binary_bytes = v->info.size;
   out->instruction_units = v->instrlen;
   out->instruction_cache_units = info.props.instr_cache_size;
   out->subgroup_size = v->info.subgroup_size;
   memcpy(out->local, v->local_size, sizeof(out->local));
   out->bindings = lowering.bindings;
   out->constlen = v->constlen;
   out->constant_data_offset = v->info.constant_data_offset;
   out->constant_data_bytes = v->constant_data_size;
   out->argument_dwords = lowering.arguments.size;
   out->constant_ubo = cs->consts_ubo.idx;
   out->driver_ubo = cs->driver_params_ubo.idx;
   out->driver_dwords = cs->driver_params_ubo.size;
   out->shared_bytes = v->shared_size;
   out->branchstack = ir3_shader_branchstack_hw(v);
   out->full_regs = v->info.max_reg + 1;
   out->half_regs = v->info.max_half_reg + 1;
   out->workgroup_id = ir3_find_sysval_regid(v, SYSTEM_VALUE_WORKGROUP_ID);
   out->local_id = ir3_find_sysval_regid(v, SYSTEM_VALUE_LOCAL_INVOCATION_ID);
   out->double_threadsize = v->info.double_threadsize;
   out->supports_double_threadsize = info.props.supports_double_threadsize;
   out->merged_regs = v->mergedregs;
   out->early_preamble = v->early_preamble;
   out->round_robin = v->cs.round_robin_mode;
   out->linear_dispatch = v->cs.force_linear_dispatch;
   *error = NULL;
   result = 0;

done:
   ralloc_free(v);
   if (shader)
      ir3_shader_destroy(shader);
   ralloc_free(nir);
   ir3_compiler_destroy(compiler);
   glsl_type_singleton_decref();
   return result;
}

struct piano_direct_driver_params
piano_direct_compute_params(const uint32_t groups[3], uint32_t subgroup)
{
   const struct ir3_driver_params_cs params = {
      .num_work_groups_x = groups[0],
      .num_work_groups_y = groups[1],
      .num_work_groups_z = groups[2],
      .subgroup_size = subgroup,
      .subgroup_id_shift = util_logbase2(subgroup),
   };
   struct piano_direct_driver_params out;
   STATIC_ASSERT(sizeof(params) == sizeof(out));
   memcpy(out.words, &params, sizeof(params));
   return out;
}
