/* SPDX-License-Identifier: MIT */
#pragma once

#include "nir_builder.h"
#include "util/u_dynarray.h"

/* An array indexed anywhere by a value stays an array, and ir3 then keeps every element in a register of its
 * own through the whole program. MLX holds the last tiles it read and its sums in one object, and only the
 * sums are indexed, by its epilogue: the tiles are written every turn and never read. Drop the stores to
 * elements below the lowest one a load can name. */

/* A value `def` is never below. */
static uint32_t
least_value(nir_shader *nir, struct hash_table *ranges, nir_scalar s, unsigned depth)
{
   if (nir_scalar_is_const(s))
      return nir_scalar_as_uint(s);
   if (!depth || s.def->bit_size != 32 || !nir_scalar_is_alu(s))
      return 0;
   const nir_op op = nir_scalar_alu_op(s);
   if (op != nir_op_iadd && op != nir_op_ior && op != nir_op_ushr)
      return 0;
   nir_scalar a = nir_scalar_chase_alu_src(s, 0), b = nir_scalar_chase_alu_src(s, 1);
   const uint32_t low = least_value(nir, ranges, a, depth - 1);
   if (op == nir_op_ushr)
      return nir_scalar_is_const(b) ? low >> (nir_scalar_as_uint(b) & 31) : 0;
   const uint32_t other = least_value(nir, ranges, b, depth - 1);
   if (op == nir_op_ior)
      return MAX2(low, other);
   /* The sum must not wrap. */
   return nir_unsigned_upper_bound(nir, ranges, a) <= UINT32_MAX - nir_unsigned_upper_bound(nir, ranges, b) ?
          low + other : 0;
}

static bool
drop_unread_elements(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   struct hash_table *ranges = _mesa_pointer_hash_table_create(NULL);
   bool progress = false;
   nir_foreach_function_temp_variable(var, impl) {
      if (!glsl_type_is_array(var->type) || !glsl_type_is_vector_or_scalar(glsl_get_array_element(var->type)))
         continue;
      const unsigned length = glsl_get_length(var->type);
      BITSET_WORD *read = rzalloc_array(ranges, BITSET_WORD, BITSET_WORDS(length));
      struct util_dynarray stores = UTIL_DYNARRAY_INIT;
      bool closed = true; /* only loads and stores of single elements */
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            nir_deref_instr *deref = instr->type == nir_instr_type_deref ? nir_instr_as_deref(instr) : NULL;
            if (!deref || nir_deref_instr_get_variable(deref) != var)
               continue;
            const bool element = deref->deref_type == nir_deref_type_array;
            closed &= element || deref->deref_type == nir_deref_type_var;
            nir_foreach_use_including_if(use, &deref->def) {
               nir_instr *user = nir_src_is_if(use) ? NULL : nir_src_use_instr(use);
               nir_intrinsic_instr *access = user && user->type == nir_instr_type_intrinsic ? nir_instr_as_intrinsic(user) : NULL;
               if (element && access && access->intrinsic == nir_intrinsic_load_deref) {
                  const nir_scalar index = nir_get_scalar(deref->arr.index.ssa, 0);
                  const uint32_t low = least_value(nir, ranges, index, 6);
                  for (unsigned i = low; i < (nir_scalar_is_const(index) ? MIN2(low + 1, length) : length); ++i)
                     BITSET_SET(read, i);
               } else if (element && access && access->intrinsic == nir_intrinsic_store_deref && use == &access->src[0]) {
                  if (nir_src_is_const(deref->arr.index))
                     util_dynarray_append(&stores, access);
               } else {
                  /* A cast would name elements this does not see. */
                  closed &= user && user->type == nir_instr_type_deref &&
                            nir_instr_as_deref(user)->deref_type == nir_deref_type_array;
               }
            }
         }
      }
      util_dynarray_foreach(&stores, nir_intrinsic_instr *, store) {
         const uint64_t at = nir_src_as_uint(nir_src_as_deref((*store)->src[0])->arr.index);
         if (closed && at < length && !BITSET_TEST(read, at)) {
            nir_instr_remove(&(*store)->instr);
            progress = true;
         }
      }
      util_dynarray_fini(&stores);
   }
   _mesa_hash_table_destroy(ranges, NULL);
   return nir_progress(progress, impl, nir_metadata_control_flow);
}
