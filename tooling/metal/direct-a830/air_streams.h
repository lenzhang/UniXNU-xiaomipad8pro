/* SPDX-License-Identifier: MIT */
#pragma once

#include "air_vectors.h"
#include "nir_control_flow.h"
#include "util/hash_table.h"

/* A thread that walks a buffer by whole vectors checks each of them, and an access that selects its own
 * address holds a register from the check to the fetch. The scheduler then has room for three fetches in
 * flight where ldg.a from one offset register keeps six, and puts a wait between stores.
 *
 * Check such a run once. Where all of it is inside the buffer, every access is the slot's constant address
 * plus one register plus an immediate; where any of it is not, the block runs as it was, so a run that
 * straddles the end reads and writes exactly what it did. */

#define PIANO_STREAM_VECTORS 8
#define PIANO_STREAM_RUNS 4

struct air_streams {
   uint32_t isam;    /* the bindings whose loads go through a descriptor, in the order of their descriptors */
   uint32_t written; /* the bindings the kernel writes */
   int32_t records;  /* the UBO of { address, bytes, 0 } per binding */
};

struct air_stream {
   nir_scalar at, size;
   nir_def *base; /* a store's 64-bit address */
   uint32_t slot; /* a load's binding */
   bool store, masked;
   uint32_t begin, end;
   unsigned count;
};

struct air_access {
   nir_intrinsic_instr *intr;
   nir_def *guard;
   struct air_stream run; /* begin is this access's displacement */
};

static bool
stream_const(nir_scalar s, uint32_t value)
{
   return nir_scalar_is_const(s) && nir_scalar_as_uint(s) == value;
}

static bool
stream_alu(nir_scalar s, nir_op op)
{
   return nir_scalar_is_alu(s) && nir_scalar_alu_op(s) == op;
}

/* size >= 16 && size - 16 >= offset */
static bool
stream_guard(nir_def *guard, nir_scalar *size, nir_scalar *offset)
{
   if (!guard || guard->num_components != 1 || guard->bit_size != 1)
      return false;
   nir_scalar g = nir_get_scalar(guard, 0);
   if (!stream_alu(g, nir_op_iand))
      return false;
   for (unsigned i = 0; i < 2; i++) {
      nir_scalar enough = nir_scalar_chase_alu_src(g, i), fits = nir_scalar_chase_alu_src(g, 1 - i);
      if (!stream_alu(enough, nir_op_uge) || !stream_alu(fits, nir_op_uge) ||
          !stream_const(nir_scalar_chase_alu_src(enough, 1), 16))
         continue;
      nir_scalar bytes = nir_scalar_chase_alu_src(enough, 0);
      nir_scalar last = nir_scalar_chase_alu_src(fits, 0);
      if (bytes.def->bit_size != 32 || !stream_alu(last, nir_op_iadd))
         continue;
      nir_scalar a = nir_scalar_chase_alu_src(last, 0), b = nir_scalar_chase_alu_src(last, 1);
      if (!(nir_scalar_equal(a, bytes) && stream_const(b, 0u - 16)) &&
          !(nir_scalar_equal(b, bytes) && stream_const(a, 0u - 16)))
         continue;
      *size = bytes;
      *offset = nir_scalar_chase_alu_src(fits, 1);
      return true;
   }
   return false;
}

static void
stream_split(nir_scalar offset, struct air_stream *run)
{
   run->at = offset;
   run->begin = 0;
   if (!stream_alu(offset, nir_op_iadd))
      return;
   for (unsigned i = 0; i < 2; i++) {
      nir_scalar c = nir_scalar_chase_alu_src(offset, i);
      if (nir_scalar_is_const(c) && nir_scalar_as_uint(c) <= INT32_MAX) {
         run->at = nir_scalar_chase_alu_src(offset, 1 - i);
         run->begin = nir_scalar_as_uint(c);
         return;
      }
   }
}

/* bcsel(guard, base + u2u64(offset [& ~3]), the null record) */
static bool
stream_store(nir_intrinsic_instr *intr, struct air_access *access)
{
   if (intr->intrinsic != nir_intrinsic_store_global_offset || nir_intrinsic_access(intr) ||
       nir_intrinsic_base(intr) || nir_intrinsic_offset_shift(intr) || !air_literal(intr->src[2].ssa, 0) ||
       intr->src[0].ssa->bit_size != 32 || intr->src[0].ssa->num_components != 4 ||
       nir_intrinsic_write_mask(intr) != 0xf)
      return false;
   nir_def *addr = intr->src[1].ssa, *guard = tile_operand(addr, nir_op_bcsel, 0);
   nir_def *inside = tile_operand(addr, nir_op_bcsel, 1);
   struct air_stream *run = &access->run;
   nir_scalar offset;
   if (!inside || !stream_guard(guard, &run->size, &offset))
      return false;
   for (unsigned i = 0; i < 2; i++) {
      nir_def *base = tile_operand(inside, nir_op_iadd, i);
      nir_def *wide = tile_operand(tile_operand(inside, nir_op_iadd, 1 - i), nir_op_u2u64, 0);
      if (!base || !wide || wide->bit_size != 32)
         continue;
      nir_scalar byte = nir_scalar_resolved(wide, 0);
      const bool masked = !nir_scalar_equal(byte, offset);
      if (masked && !(stream_alu(byte, nir_op_iand) &&
                      nir_scalar_equal(nir_scalar_chase_alu_src(byte, 0), offset) &&
                      stream_const(nir_scalar_chase_alu_src(byte, 1), ~3u)))
         continue;
      stream_split(offset, run);
      if (run->begin % 4)
         return false;
      run->base = base;
      run->store = true;
      run->masked = masked;
      access->guard = guard;
      return true;
   }
   return false;
}

/* load_ssbo(descriptor, bcsel(guard, offset, 0)), its size from the same binding's record */
static bool
stream_load(nir_intrinsic_instr *intr, const struct air_streams *state, struct air_access *access)
{
   if (intr->intrinsic != nir_intrinsic_load_ssbo || intr->def.bit_size != 32 || intr->def.num_components != 4 ||
       nir_intrinsic_access(intr) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER) ||
       nir_intrinsic_offset_shift(intr) || !nir_def_is_intrinsic(intr->src[0].ssa))
      return false;
   nir_intrinsic_instr *desc = nir_def_as_intrinsic(intr->src[0].ssa);
   if (desc->intrinsic != nir_intrinsic_bindless_resource_ir3 || !nir_src_is_const(desc->src[0]))
      return false;
   struct air_stream *run = &access->run;
   unsigned nth = nir_src_as_uint(desc->src[0]), slot = UINT32_MAX;
   u_foreach_bit(binding, state->isam)
      if (!nth--)
         slot = binding;
   nir_def *addr = intr->src[1].ssa, *guard = tile_operand(addr, nir_op_bcsel, 0);
   nir_def *inside = tile_operand(addr, nir_op_bcsel, 1);
   nir_scalar offset;
   if (slot == UINT32_MAX || (state->written & (1u << slot)) || !inside ||
       !air_literal(tile_operand(addr, nir_op_bcsel, 2), 0) || !stream_guard(guard, &run->size, &offset) ||
       !nir_scalar_equal(nir_scalar_resolved(inside, 0), offset))
      return false;
   nir_scalar bytes = run->size;
   if (stream_alu(bytes, nir_op_iand) && stream_const(nir_scalar_chase_alu_src(bytes, 1), ~3u))
      bytes = nir_scalar_chase_alu_src(bytes, 0);
   if (!nir_scalar_is_intrinsic(bytes) || nir_scalar_intrinsic_op(bytes) != nir_intrinsic_load_ubo)
      return false;
   nir_intrinsic_instr *record = nir_def_as_intrinsic(bytes.def);
   if (!nir_src_is_const(record->src[0]) || nir_src_as_int(record->src[0]) != state->records ||
       !nir_src_is_const(record->src[1]) || record->def.bit_size != 32 ||
       nir_src_as_uint(record->src[1]) + 4 * bytes.comp != 16 * slot + 8)
      return false;
   stream_split(offset, run);
   run->slot = slot;
   access->guard = guard;
   return true;
}

static bool
stream_access(nir_instr *instr, const struct air_streams *state, struct air_access *access)
{
   *access = (struct air_access){0};
   if (instr->type != nir_instr_type_intrinsic)
      return false;
   access->intr = nir_instr_as_intrinsic(instr);
   return stream_store(access->intr, access) || stream_load(access->intr, state, access);
}

static bool
stream_same(const struct air_stream *a, const struct air_stream *b)
{
   return a->store == b->store && a->base == b->base && a->slot == b->slot && a->masked == b->masked &&
          nir_scalar_equal(a->at, b->at) && nir_scalar_equal(a->size, b->size);
}

/* The instruction may run in either copy of the block: it does not talk to another thread. */
static bool
stream_copyable(nir_instr *instr)
{
   if (instr->type == nir_instr_type_alu || instr->type == nir_instr_type_load_const ||
       instr->type == nir_instr_type_undef || instr->type == nir_instr_type_jump)
      return true;
   if (instr->type != nir_instr_type_intrinsic)
      return false;
   switch (nir_instr_as_intrinsic(instr)->intrinsic) {
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_load_ubo:
   case nir_intrinsic_bindless_resource_ir3:
   case nir_intrinsic_load_global:
   case nir_intrinsic_load_global_offset:
   case nir_intrinsic_store_global:
   case nir_intrinsic_store_global_offset:
      return true;
   default:
      return false;
   }
}

/* Defined ahead of the first access, so the one check can read it. */
static bool
stream_before(const nir_def *def, const nir_instr *first)
{
   const nir_instr *instr = nir_def_instr(def);
   return instr->block != first->block || instr->index < first->index;
}

static void
stream_direct(nir_builder *b, nir_block *block, const struct air_streams *state, const struct air_stream *runs,
              uint32_t taken, nir_def *const *at, nir_def *const *base)
{
   b->cursor = nir_before_block(block);
   nir_def *yes = nir_imm_true(b);
   nir_foreach_instr_safe(instr, block) {
      struct air_access a;
      if (!stream_access(instr, state, &a))
         continue;
      u_foreach_bit(i, taken) {
         if (!stream_same(&runs[i], &a.run))
            continue;
         b->cursor = nir_before_instr(instr);
         /* The instruction takes eight bits of displacement. */
         nir_def *offset = nir_iadd_imm(b, at[i], a.run.begin & ~255u);
         if (a.run.store)
            nir_store_global_offset(b, a.intr->src[0].ssa, base[i], offset, .base = a.run.begin & 255,
                                    .align_mul = 4, .write_mask = 0xf);
         else
            nir_def_rewrite_uses(&a.intr->def,
                                 nir_load_global_offset(b, 4, 32, base[i], offset, .base = a.run.begin & 255,
                                                        .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER,
                                                        .align_mul = 4));
         /* The check also picks the loaded words. */
         nir_foreach_use_safe(use, a.guard) {
            nir_instr *user = nir_src_use_instr(use);
            if (user->block == block && user->type == nir_instr_type_alu)
               nir_src_rewrite(use, yes);
         }
         nir_instr_remove(instr);
         break;
      }
   }
}

static bool
stream_block(nir_builder *b, nir_block *block, const struct air_streams *state)
{
   struct air_stream runs[PIANO_STREAM_RUNS];
   unsigned count = 0;
   nir_instr *first = NULL;
   bool copyable = true;
   nir_foreach_instr(instr, block) {
      struct air_access a;
      const bool access = stream_access(instr, state, &a);
      if (access && !first)
         first = instr;
      copyable &= !first || stream_copyable(instr);
      if (!access)
         continue;
      unsigned i = 0;
      while (i < count && !stream_same(&runs[i], &a.run))
         i++;
      if (i == PIANO_STREAM_RUNS)
         continue;
      if (i == count)
         runs[count++] = a.run;
      runs[i].begin = MIN2(runs[i].begin, a.run.begin);
      runs[i].end = MAX2(runs[i].end, a.run.begin + 16);
      runs[i].count++;
   }
   uint32_t taken = 0;
   for (unsigned i = 0; copyable && i < count; i++)
      if (runs[i].count >= PIANO_STREAM_VECTORS && runs[i].end - runs[i].begin <= 16 * runs[i].count &&
          stream_before(runs[i].at.def, first) && stream_before(runs[i].size.def, first) &&
          (!runs[i].store || stream_before(runs[i].base, first)))
         taken |= 1u << i;
   if (!taken)
      return false;

   b->cursor = nir_before_instr(first);
   nir_def *inside = NULL, *at[PIANO_STREAM_RUNS], *base[PIANO_STREAM_RUNS];
   u_foreach_bit(i, taken) {
      nir_def *size = nir_mov_scalar(b, runs[i].size), *offset = nir_mov_scalar(b, runs[i].at);
      /* No sum of the run wraps then: offset + end <= size. */
      nir_def *fits = nir_iand(b, nir_uge_imm(b, size, runs[i].end),
                               nir_uge(b, nir_iadd_imm(b, size, 0u - runs[i].end), offset));
      inside = inside ? nir_iand(b, inside, fits) : fits;
      at[i] = runs[i].masked ? nir_iand_imm(b, offset, ~3u) : offset;
      base[i] = runs[i].store ? runs[i].base :
         nir_pack_64_2x32(b, nir_load_ubo(b, 2, 32, nir_imm_int(b, state->records), nir_imm_int(b, 16 * runs[i].slot),
                                          .align_mul = 16, .range_base = 16 * runs[i].slot, .range = 16));
   }
   nir_if *check = nir_push_if(b, inside);
   nir_pop_if(b, check);
   nir_block *rest = nir_cf_node_as_block(nir_cf_node_next(&check->cf_node));
   /* A constant would become a register too, and no copy could tell its displacements. */
   nir_foreach_instr_safe(instr, rest)
      if (instr->type == nir_instr_type_load_const || instr->type == nir_instr_type_undef)
         nir_instr_move(nir_before_impl(b->impl), instr);
   nir_lower_ssa_defs_to_regs_block(rest);

   /* An if or a phi that follows reads its registers at the end of this block. Those reads stay behind both. */
   nir_cursor end = nir_after_block_before_jump(rest);
   nir_foreach_instr_reverse(instr, rest) {
      if (instr->type == nir_instr_type_jump)
         continue;
      if (instr->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_reg)
         break;
      end = nir_before_instr(instr);
   }

   nir_cf_list whole, copy;
   nir_cf_extract(&whole, nir_before_block(rest), end);
   struct hash_table *remap = _mesa_pointer_hash_table_create(NULL);
   nir_cf_list_clone(&copy, &whole, &check->cf_node, remap);
   _mesa_hash_table_destroy(remap, NULL);
   nir_cf_reinsert(&copy, nir_before_cf_list(&check->then_list));
   nir_cf_reinsert(&whole, nir_before_cf_list(&check->else_list));
   stream_direct(b, nir_if_first_then_block(check), state, runs, taken, at, base);
   return true;
}

/* A run is a loop until something unrolls it. */
static bool
stream_loops(nir_shader *nir, const struct air_streams *state)
{
   nir_foreach_block(block, nir_shader_get_entrypoint(nir)) {
      nir_cf_node *node = block->cf_node.parent;
      while (node->type == nir_cf_node_if)
         node = node->parent;
      if (node->type != nir_cf_node_loop)
         continue;
      nir_foreach_instr(instr, block) {
         struct air_access a;
         if (stream_access(instr, state, &a))
            return true;
      }
   }
   return false;
}

static bool
check_streams_once(nir_shader *nir, const struct air_streams *state)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   bool progress = false;
   nir_foreach_block_safe(block, impl) {
      nir_metadata_require(impl, nir_metadata_instr_index);
      if (stream_block(&b, block, state))
         progress = nir_progress(true, impl, nir_metadata_none);
   }
   if (!progress)
      return nir_no_progress(impl);
   nir_lower_reg_intrinsics_to_ssa_impl(impl);
   return true;
}
