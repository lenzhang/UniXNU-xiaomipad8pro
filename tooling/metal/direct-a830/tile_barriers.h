/* SPDX-License-Identifier: MIT */
#pragma once

#include "tile_lanes.h"

/* The threads of an Apple simdgroup run in step, and kernels may lean on it, so the translator puts a barrier
 * between any two accesses it cannot show to be apart. MLX's block loaders copy a tile cell by cell, each
 * thread its own cells, at strides (24 and 136 halves) its rules do not cover: sixteen barriers a tile, each
 * a wait for the load before it. Here the size of the threadgroup is known, and with it every address of
 * every thread. Drop a barrier when no thread touches after it what another one touched before it, one of
 * them writing. */

enum { BARRIER_MANY = UINT16_MAX, BARRIER_BLOCKS = 1024 };
#define BARRIER_DEVICE (nir_var_mem_ssbo | nir_var_mem_global | nir_var_image)

/* What has been touched since the last barrier that stands. */
struct tile_touched {
   uint16_t *writer, *reader; /* by byte of threadgroup memory: 0, the thread plus one, or BARRIER_MANY */
   uint32_t size;
   enum thread_order order;   /* of the threads' numbers above; THREAD_ANY until one matters */
   bool unknown;              /* an access that may be anywhere */
   nir_variable_mode device;  /* other memory that may have been written */
};

struct tile_access {
   nir_def *offset;
   uint32_t base, bytes;
   bool shared, write, unknown;
   nir_variable_mode device; /* other memory it may write */
};

static struct tile_access
tile_access(nir_instr *instr)
{
   if (instr->type == nir_instr_type_call)
      return (struct tile_access){.shared = true, .write = true, .unknown = true, .device = BARRIER_DEVICE};
   if (instr->type != nir_instr_type_intrinsic)
      return (struct tile_access){0};
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   switch (intr->intrinsic) {
   case nir_intrinsic_load_shared:
      return (struct tile_access){.offset = intr->src[0].ssa, .base = nir_intrinsic_base(intr), .shared = true,
                                  .bytes = intr->def.num_components * intr->def.bit_size / 8};
   case nir_intrinsic_store_shared:
      return (struct tile_access){.offset = intr->src[1].ssa, .base = nir_intrinsic_base(intr), .shared = true,
                                  .bytes = nir_src_num_components(intr->src[0]) * nir_src_bit_size(intr->src[0]) / 8,
                                  .write = true};
   case nir_intrinsic_barrier:
      return (struct tile_access){0};
   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_store_global: /* the one may be the other's memory */
      return (struct tile_access){.device = nir_var_mem_ssbo | nir_var_mem_global};
   case nir_intrinsic_store_deref:
   case nir_intrinsic_load_deref:
      if (nir_deref_mode_is(nir_src_as_deref(intr->src[0]), nir_var_function_temp))
         return (struct tile_access){0};
      return (struct tile_access){.shared = true, .write = true, .unknown = true, .device = BARRIER_DEVICE};
   default:
      if (nir_intrinsic_infos[intr->intrinsic].flags & NIR_INTRINSIC_CAN_ELIMINATE)
         return (struct tile_access){0};
      return (struct tile_access){.shared = true, .write = true, .unknown = true, .device = BARRIER_DEVICE};
   }
}

/* The byte thread `t` starts at; false where that is not known. */
static bool
tile_access_at(const struct thread_lists *lists, const struct tile_access *access, unsigned t, enum thread_order *order,
               uint32_t *at)
{
   const struct thread_list *list = access->offset->index < lists->defs ? &lists->of[access->offset->index] : NULL;
   if (!list || list->order == THREAD_NONE || access->offset->num_components != 1 || access->offset->bit_size != 32)
      return false;
   *order = list->order;
   *at = list->values[list->order == THREAD_ANY ? 0 : t].u32 + access->base;
   return true;
}

/* Whether another thread than the one that makes it may meet `access` in what has been touched. */
static bool
tile_access_meets(const struct thread_lists *lists, const struct tile_touched *touched, const struct tile_access *access)
{
   if (!access->shared)
      return false;
   if (access->unknown || touched->unknown)
      return true;
   for (unsigned t = 0; t < lists->threads; ++t) {
      enum thread_order order;
      uint32_t at;
      if (!tile_access_at(lists, access, t, &order, &at) || at >= touched->size || access->bytes > touched->size - at ||
          (order != THREAD_ANY && touched->order != THREAD_ANY && order != touched->order))
         return true;
      /* Numbers of two orders do not compare, and THREAD_ANY's are of all threads at once. */
      for (uint32_t byte = at; byte < at + access->bytes; ++byte) {
         const uint16_t me = t + 1, writer = touched->writer[byte], reader = touched->reader[byte];
         if ((writer && writer != me) || (access->write && reader && reader != me))
            return true;
      }
   }
   return false;
}

static void
touch_tile(const struct thread_lists *lists, struct tile_touched *touched, const struct tile_access *access)
{
   touched->device |= access->device;
   if (!access->shared || touched->unknown)
      return;
   touched->unknown |= access->unknown;
   for (unsigned t = 0; !touched->unknown && t < lists->threads; ++t) {
      enum thread_order order;
      uint32_t at;
      if (!tile_access_at(lists, access, t, &order, &at) || at >= touched->size || access->bytes > touched->size - at ||
          (order != THREAD_ANY && touched->order != THREAD_ANY && order != touched->order)) {
         touched->unknown = true;
         return;
      }
      touched->order = order == THREAD_ANY ? touched->order : order;
      uint16_t *by = access->write ? touched->writer : touched->reader;
      for (uint32_t byte = at; byte < at + access->bytes; ++byte)
         by[byte] = by[byte] && by[byte] != t + 1 ? BARRIER_MANY : t + 1;
   }
}

/* A barrier every thread of a threadgroup or of a wave comes to, that orders no memory for others than those. */
static nir_intrinsic_instr *
thread_barrier(nir_instr *instr)
{
   nir_intrinsic_instr *intr = instr->type == nir_instr_type_intrinsic ? nir_instr_as_intrinsic(instr) : NULL;
   return intr && intr->intrinsic == nir_intrinsic_barrier &&
          (nir_intrinsic_execution_scope(intr) == SCOPE_WORKGROUP || nir_intrinsic_execution_scope(intr) == SCOPE_SUBGROUP) &&
          nir_intrinsic_memory_scope(intr) <= nir_intrinsic_execution_scope(intr) ? intr : NULL;
}

/* The memory a barrier orders for every thread of the threadgroup. */
static nir_variable_mode
tile_barrier_modes(nir_instr *instr)
{
   if (instr->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_barrier)
      return 0;
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   const nir_memory_semantics both = NIR_MEMORY_ACQUIRE | NIR_MEMORY_RELEASE;
   return nir_intrinsic_execution_scope(intr) == SCOPE_WORKGROUP && nir_intrinsic_memory_scope(intr) >= SCOPE_WORKGROUP &&
          (nir_intrinsic_memory_semantics(intr) & both) == both ? nir_intrinsic_memory_modes(intr) : 0;
}

/* The memory other than the threadgroup's that may be written before `block` is entered. */
static nir_variable_mode
device_written_before(nir_block *block, BITSET_WORD *seen)
{
   nir_variable_mode modes = 0;
   nir_foreach_pred(from, block) {
      if (BITSET_TEST(seen, from->index))
         continue;
      BITSET_SET(seen, from->index);
      nir_foreach_instr(instr, from)
         modes |= tile_access(instr).device;
      modes |= device_written_before(from, seen);
   }
   return modes;
}

/* Whether `barrier` orders two accesses: one of `touched`, and one between it and the next to order as much. */
static bool
tile_barrier_needed(const struct thread_lists *lists, const struct tile_touched *touched, nir_intrinsic_instr *barrier)
{
   const nir_variable_mode modes = nir_intrinsic_memory_modes(barrier);
   nir_variable_mode device = modes & BARRIER_DEVICE;
   bool shared = modes & nir_var_mem_shared;
   if (!modes || (modes & ~(nir_var_mem_shared | BARRIER_DEVICE)) || (device & touched->device))
      return true;
   for (nir_instr *next = nir_instr_next(&barrier->instr); next; next = nir_instr_next(next)) {
      const nir_variable_mode ends = tile_barrier_modes(next);
      shared &= !(ends & nir_var_mem_shared);
      device &= ~ends;
      if (!shared && !device)
         return false;
      const struct tile_access access = tile_access(next);
      if ((device & access.device) || (shared && tile_access_meets(lists, touched, &access)))
         return true;
   }
   return true; /* what follows the block is not looked at */
}

static bool
drop_idle_barriers(nir_shader *nir, unsigned wave)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_metadata_require(impl, nir_metadata_block_index);
   struct thread_lists lists = {0};
   struct tile_touched touched = {.size = nir->info.shared_size};
   BITSET_WORD *seen = NULL;
   bool progress = false;
   if (impl->num_blocks > BARRIER_BLOCKS)
      return false;
   nir_foreach_block(block, impl) {
      unsigned barriers = 0;
      nir_foreach_instr(instr, block)
         barriers += thread_barrier(instr) != NULL;
      if (barriers < 3) /* the first and the last of a block stand */
         continue;
      if (!lists.of) {
         if (!list_thread_values(nir, wave, &lists))
            return false;
         touched.writer = rzalloc_array(lists.of, uint16_t, touched.size);
         touched.reader = rzalloc_array(lists.of, uint16_t, touched.size);
         seen = ralloc_array(lists.of, BITSET_WORD, BITSET_WORDS(impl->num_blocks + 1));
      }
      memset(seen, 0, BITSET_WORDS(impl->num_blocks + 1) * sizeof(*seen));
      touched.unknown = true;
      touched.device = device_written_before(block, seen);
      nir_foreach_instr_safe(instr, block) {
         const nir_variable_mode modes = tile_barrier_modes(instr);
         nir_intrinsic_instr *barrier = thread_barrier(instr);
         if (barrier && !tile_barrier_needed(&lists, &touched, barrier)) {
            nir_instr_remove(instr);
            progress = true;
         } else if (!modes) {
            const struct tile_access access = tile_access(instr);
            touch_tile(&lists, &touched, &access);
         } else {
            if (modes & nir_var_mem_shared) {
               memset(touched.writer, 0, touched.size * sizeof(uint16_t));
               memset(touched.reader, 0, touched.size * sizeof(uint16_t));
               touched.unknown = false;
               touched.order = THREAD_ANY;
            }
            touched.device &= ~modes;
         }
      }
   }
   ralloc_free(lists.of);
   return nir_progress(progress, impl, nir_metadata_control_flow);
}
