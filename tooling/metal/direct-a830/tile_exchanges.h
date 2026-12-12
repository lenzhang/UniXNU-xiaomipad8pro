/* SPDX-License-Identifier: MIT */
#pragma once

#include "tile_loops.h"

/* Evaluate a small integer address DAG over every invocation of a fixed
 * one-dimensional workgroup. The caller pins linear dispatch and single
 * waves. No assumptions about group IDs, uniforms or loop counters. */
static bool
lane_value(nir_scalar s, unsigned x, unsigned wave, unsigned *budget, uint32_t *out)
{
   if (!*budget || (s.def->bit_size != 32 && s.def->bit_size != 1))
      return false;
   --*budget;
   if (nir_scalar_is_const(s)) {
      *out = nir_scalar_as_uint(s);
      return true;
   }
   if (nir_scalar_is_intrinsic(s)) {
      switch (nir_scalar_intrinsic_op(s)) {
      case nir_intrinsic_load_local_invocation_id: *out = s.comp ? 0 : x; return true;
      case nir_intrinsic_load_local_invocation_index: *out = x; return true;
      case nir_intrinsic_load_subgroup_id: *out = x / wave; return true;
      case nir_intrinsic_load_subgroup_size: *out = wave; return true;
      case nir_intrinsic_load_subgroup_invocation: *out = x % wave; return true;
      default: return false;
      }
   }
   if (!nir_scalar_is_alu(s))
      return false;
   nir_op op = nir_scalar_alu_op(s);
   if (s.def->bit_size == 1 && op != nir_op_ine && op != nir_op_uge &&
       op != nir_op_iand && op != nir_op_ior && op != nir_op_ixor && op != nir_op_bcsel)
      return false;
   switch (op) {
   case nir_op_iadd: case nir_op_imul: case nir_op_iand: case nir_op_ior:
   case nir_op_ixor: case nir_op_ishl: case nir_op_ushr: case nir_op_ine:
   case nir_op_uge: case nir_op_bcsel: case nir_op_b2i32: case nir_op_ineg:
      break;
   default:
      return false;
   }
   uint32_t v[3];
   for (unsigned i = 0; i < nir_op_infos[op].num_inputs; ++i)
      if (!lane_value(nir_scalar_chase_alu_src(s, i), x, wave, budget, &v[i]))
         return false;
   switch (op) {
   case nir_op_iadd: *out = v[0] + v[1]; break;
   case nir_op_imul: *out = v[0] * v[1]; break;
   case nir_op_iand: *out = v[0] & v[1]; break;
   case nir_op_ior: *out = v[0] | v[1]; break;
   case nir_op_ixor: *out = v[0] ^ v[1]; break;
   case nir_op_ishl: *out = v[0] << (v[1] & 31); break;
   case nir_op_ushr: *out = v[0] >> (v[1] & 31); break;
   case nir_op_ine: *out = v[0] != v[1]; break;
   case nir_op_uge: *out = v[0] >= v[1]; break;
   case nir_op_bcsel: *out = v[0] ? v[1] : v[2]; break;
   case nir_op_b2i32: *out = !!v[0]; break;
   case nir_op_ineg: *out = -v[0]; break;
   default: return false;
   }
   return true;
}

/* A lane-relative tile pointer can advance alongside a bottom-tested
 * induction variable. Its kth value is initial + k * step. Only the
 * direct additive recurrence is accepted, with a single backedge. */
static bool
lane_limit(nir_def *offset, uint32_t limit, unsigned size, unsigned wave)
{
   nir_def *initial, *next;
   uint32_t inc, count;
   nir_loop *loop = tile_recurrence(offset, &initial, &next);
   if (loop) {
      if (tile_operand(next, nir_op_iadd, 0) != offset ||
          !tile_literal(tile_operand(next, nir_op_iadd, 1), &inc) ||
          !tile_counter(loop, &count) || (uint64_t)inc * (count - 1) > limit)
         return false;
      limit -= inc * (count - 1);
      offset = initial;
   }
   for (unsigned x = 0; x < size; ++x) {
      uint32_t value;
      unsigned budget = 128;
      if (!lane_value(nir_get_scalar(offset, 0), x, wave, &budget, &value) || value > limit)
         return false;
   }
   return true;
}

/* Use the actual single-wave mapping for fixed, complete waves. The
 * caller forces linear dispatch if the proof changes any predicate. */
static bool
fold_lane_limit(nir_builder *b, nir_alu_instr *alu, void *data)
{
   const unsigned wave = *(const unsigned *)data;
   const uint16_t *size = b->shader->info.workgroup_size;
   uint32_t limit, bias;
   if (alu->op != nir_op_uge || alu->def.num_components != 1 || alu->def.bit_size != 1 ||
       size[1] != 1 || size[2] != 1 || size[0] % wave ||
       !tile_literal(tile_operand(&alu->def, nir_op_uge, 0), &limit) ||
       limit >= b->shader->info.shared_size)
      return false;
   nir_def *offset = tile_operand(&alu->def, nir_op_uge, 1);
   if (!offset || offset->bit_size != 32)
      return false;
   if (tile_literal(tile_operand(offset, nir_op_iadd, 1), &bias) && bias <= limit) {
      limit -= bias;
      offset = tile_operand(offset, nir_op_iadd, 0);
   }
   if (!offset || !lane_limit(offset, limit, size[0], wave))
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def_replace(&alu->def, nir_imm_true(b));
   return true;
}

static bool
lane_word(nir_intrinsic_instr *intr, unsigned x, unsigned wave, unsigned bytes, uint32_t *word)
{
   nir_def *offset = intr->src[intr->intrinsic == nir_intrinsic_store_shared].ssa;
   uint32_t addr;
   unsigned budget = 64;
   if (offset->bit_size != 32 || offset->num_components != 1 ||
       !lane_value(nir_get_scalar(offset, 0), x, wave, &budget, &addr))
      return false;
   uint64_t byte = (uint64_t)addr + nir_intrinsic_base(intr);
   if ((byte & 3) || byte + 4 > bytes)
      return false;
   *word = byte / 4;
   return true;
}

static nir_instr *
next_exchange_op(nir_instr *instr)
{
   while (instr && (instr = nir_instr_next(instr))) {
      if (instr->type != nir_instr_type_load_const && instr->type != nir_instr_type_alu)
         return instr;
   }
   return NULL;
}

static nir_intrinsic_instr *
exchange_access(nir_instr *instr, nir_intrinsic_op op)
{
   if (!instr || instr->type != nir_instr_type_intrinsic)
      return NULL;
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   if (intr->intrinsic != op || nir_intrinsic_access(intr))
      return NULL;
   if (op == nir_intrinsic_store_shared && nir_intrinsic_write_mask(intr) != 1)
      return NULL;
   nir_def *data = op == nir_intrinsic_store_shared ? intr->src[0].ssa : &intr->def;
   return data->num_components == 1 && data->bit_size == 32 ? intr : NULL;
}

struct exchange_round {
   nir_intrinsic_instr *store, *load;
   nir_instr *publish, *consume;
   unsigned delta;
   bool up;
};

/* The ten rounds may be an inclusive scan followed by a butterfly
 * reduction of the same 0/1 value over 32 lanes. The exchange proof
 * below already established the exact peer of every read and retained
 * a workgroup rendezvous on either side. Check the integer recurrence
 * and each stage's lane enable independently of the address proof. */
static void
count_exchange_bits(nir_builder *b, struct exchange_round *rounds, unsigned n, unsigned wave)
{
   if (wave != 64 || n != 10)
      return;
   nir_def *bit = rounds[0].store->src[0].ssa;
   nir_def *pred = tile_operand(bit, nir_op_b2i32, 0);
   if (!pred || pred->bit_size != 1)
      return;

   nir_def *prefix = bit, *total = bit;
   for (unsigned i = 0; i < n; ++i) {
      struct exchange_round *r = &rounds[i];
      unsigned step = 1u << (i % 5);
      nir_def *old = i < 5 ? prefix : total;
      if (r->up != (i < 5) || r->delta != step || r->store->src[0].ssa != old)
         return;
      nir_instr *add = nir_instr_next(r->consume);
      if (!add || add->type != nir_instr_type_alu)
         return;
      nir_def *sum = &nir_instr_as_alu(add)->def, *peer = &r->load->def;
      nir_def *a = tile_operand(sum, nir_op_iadd, 0), *c = tile_operand(sum, nir_op_iadd, 1);
      if (sum->num_components != 1 || !((a == old && c == peer) || (a == peer && c == old)))
         return;
      if (!r->up) {
         total = sum;
         continue;
      }

      nir_instr *select = nir_instr_next(add);
      if (!select || select->type != nir_instr_type_alu)
         return;
      prefix = &nir_instr_as_alu(select)->def;
      nir_def *enable = tile_operand(prefix, nir_op_bcsel, 0);
      if (!enable || prefix->num_components != 1 || tile_operand(prefix, nir_op_bcsel, 1) != sum ||
          tile_operand(prefix, nir_op_bcsel, 2) != old)
         return;
      for (unsigned x = 0; x < b->shader->info.workgroup_size[0]; ++x) {
         unsigned budget = 64;
         uint32_t on;
         if (!lane_value(nir_get_scalar(enable, 0), x, wave, &budget, &on) ||
             !!on != ((x & 31) >= step))
            return;
      }
   }

   /* The subgroup ballot contains two independent Metal SIMD groups.
    * Include the current lane without ever shifting a 32-bit 1 by 32.
    * The last shared store is observable, so also reconstruct the sum
    * of the aligned 16-lane half before the final butterfly step. */
   b->cursor = nir_after_instr(rounds[0].publish);
   nir_def *lane = nir_load_subgroup_invocation(b);
   nir_def *bits = nir_ballot(b, 2, 32, pred);
   nir_def *mask = nir_bcsel(b, nir_uge_imm(b, lane, 32), nir_channel(b, bits, 1), nir_channel(b, bits, 0));
   nir_def *through = nir_ushr(b, nir_imm_int(b, -1), nir_iand_imm(b, nir_inot(b, lane), 31));
   nir_def *half = nir_ishl(b, nir_imm_int(b, 65535), nir_iand_imm(b, lane, 16));
   nir_def_rewrite_uses(prefix, nir_bit_count(b, nir_iand(b, mask, through)));
   nir_def_rewrite_uses(total, nir_bit_count(b, mask));
   nir_def_rewrite_uses(rounds[9].store->src[0].ssa, nir_bit_count(b, nir_iand(b, mask, half)));
}

/* A single straight-line chain. Every addressed word has exactly one
 * writer. A later write by that same lane kills each intermediate store.
 * Forward every read. Keep the first and last rendezvous around the
 * final write, so no effects outside the chain lose ordering or see
 * different shared contents. */
static nir_instr *
lower_exchange_chain(nir_builder *b, nir_intrinsic_instr *first, unsigned wave, int16_t *owner)
{
   const unsigned bytes = b->shader->info.shared_size;
   const unsigned size = b->shader->info.workgroup_size[0];
   memset(owner, 0xff, bytes / 4 * sizeof(*owner));
   for (unsigned x = 0; x < size; ++x) {
      uint32_t word;
      if (!lane_word(first, x, wave, bytes, &word) || owner[word] >= 0)
         return NULL;
      owner[word] = x;
   }

   struct exchange_round rounds[16];
   unsigned n = 0, cluster = 1;
   nir_intrinsic_instr *store = first;
   while (store && n < ARRAY_SIZE(rounds) &&
          store->src[1].ssa == first->src[1].ssa &&
          nir_intrinsic_base(store) == nir_intrinsic_base(first)) {
      nir_instr *publish = next_exchange_op(&store->instr);
      if (!tile_barrier(publish))
         break;
      nir_intrinsic_instr *load = exchange_access(next_exchange_op(publish), nir_intrinsic_load_shared);
      if (!load || !tile_barrier(next_exchange_op(&load->instr)))
         break;

      /* A butterfly sum of two aligned k-wide constant clusters is
       * constant across 2k lanes by commutativity of modular addition.
       * This justifies reading the corresponding lane instead of lane
       * zero of the other cluster. Never apply this to floating point. */
      if (cluster > 1) {
         nir_def *sum = store->src[0].ssa;
         nir_def *a = tile_operand(sum, nir_op_iadd, 0), *c = tile_operand(sum, nir_op_iadd, 1);
         nir_def *old = rounds[n - 1].store->src[0].ssa, *peer = &rounds[n - 1].load->def;
         if (!((a == old && c == peer) || (c == old && a == peer)))
            cluster = 1;
      }
      unsigned scans = 0x1f;
      bool butterfly = cluster <= 16;
      for (unsigned x = 0; x < size; ++x) {
         uint32_t word;
         if (!lane_word(load, x, wave, bytes, &word) || owner[word] < 0) {
            scans = 0;
            butterfly = false;
            break;
         }
         unsigned y = owner[word];
         butterfly &= y == ((x ^ cluster) & ~(cluster - 1));
         for (unsigned k = 0; k < 5; ++k)
            if (y != ((x & 31) < (1u << k) ? x : x - (1u << k)))
               scans &= ~(1u << k);
      }
      if (!butterfly && !scans)
         break;
      rounds[n++] = (struct exchange_round){
         store, load, publish, next_exchange_op(&load->instr),
         butterfly ? cluster : 1u << __builtin_ctz(scans), !butterfly
      };
      cluster = butterfly ? cluster * 2 : 1;
      store = exchange_access(next_exchange_op(rounds[n - 1].consume), nir_intrinsic_store_shared);
   }
   if (n < 2)
      return NULL;
   count_exchange_bits(b, rounds, n, wave);
   for (unsigned j = 0; j < n; ++j) {
      struct exchange_round *r = &rounds[j];
      b->cursor = nir_before_instr(&r->load->instr);
      nir_def *value = r->store->src[0].ssa;
      nir_def *delta = nir_imm_int(b, r->delta);
      nir_def *result;
      if (r->up) {
         nir_def *lane = nir_iand_imm(b, nir_load_subgroup_invocation(b), 31);
         result = nir_bcsel(b, nir_uge(b, lane, delta), nir_shuffle_up(b, value, delta), value);
      } else {
         result = nir_shuffle_xor(b, value, delta);
      }
      nir_def_replace(&r->load->def, result);
      if (j)
         nir_instr_remove(r->publish);
      if (j + 1 < n) {
         nir_instr_remove(&r->store->instr);
         nir_instr_remove(r->consume);
      }
   }
   return rounds[n - 1].consume;
}

/* Merge rendezvous separating guarded writes between two retained
 * rendezvous. Test every possible writer, even when the guard is false.
 * The intervening code must consist solely of arithmetic and single-word
 * stores to pairwise distinct addresses. Never move a guard or a store. */
static nir_instr *
guarded_store(nir_instr *join, nir_intrinsic_instr **store)
{
   if (next_exchange_op(join))
      return NULL;
   nir_if *branch = nir_block_get_following_if(join->block);
   if (!branch)
      return NULL;
   nir_block *then = nir_if_first_then_block(branch);
   nir_block *otherwise = nir_if_first_else_block(branch);
   if (then != nir_if_last_then_block(branch) || otherwise != nir_if_last_else_block(branch) ||
       !exec_list_is_empty(&otherwise->instr_list) || !exec_list_is_singular(&then->instr_list))
      return NULL;
   *store = exchange_access(nir_block_first_instr(then), nir_intrinsic_store_shared);
   if (!*store)
      return NULL;
   nir_block *after = nir_cf_node_as_block(nir_cf_node_next(&branch->cf_node));
   if (exec_list_is_empty(&after->instr_list) || !tile_barrier(nir_block_first_instr(after)))
      return NULL;
   return nir_block_first_instr(after);
}

static bool
merge_guarded_stores(nir_instr *start, unsigned size, unsigned wave, unsigned bytes, int16_t *owner)
{
   memset(owner, 0xff, bytes / 4 * sizeof(*owner));
   nir_instr *join = start;
   bool progress = false;
   for (;;) {
      nir_intrinsic_instr *store;
      nir_instr *next = guarded_store(join, &store);
      if (!next)
         break;
      for (unsigned x = 0; x < size; ++x) {
         uint32_t word;
         if (!lane_word(store, x, wave, bytes, &word) || owner[word] >= 0)
            return progress;
         owner[word] = x;
      }
      if (join != start) {
         nir_instr_remove(join);
         progress = true;
      }
      join = next;
   }
   return progress;
}

static bool
lower_tile_exchanges(nir_shader *nir, unsigned wave)
{
   const uint16_t *local = nir->info.workgroup_size;
   if (nir->info.workgroup_size_variable || local[1] != 1 || local[2] != 1 ||
       !local[0] || local[0] > 1024 || local[0] % 32 || !wave || wave % 32 ||
       nir->info.derivative_group != DERIVATIVE_GROUP_NONE || nir->info.shared_size < 4)
      return false;
   nir_builder b = nir_builder_create(nir_shader_get_entrypoint(nir));
   int16_t *owner = malloc(nir->info.shared_size / 4 * sizeof(*owner));
   if (!owner)
      return false;
   bool progress = false;
   nir_foreach_block(block, b.impl) {
      nir_foreach_instr(instr, block) {
         if (tile_barrier(instr) && nir_block_get_following_if(block))
            progress |= merge_guarded_stores(instr, local[0], wave, nir->info.shared_size, owner);
         nir_intrinsic_instr *store = exchange_access(instr, nir_intrinsic_store_shared);
         if (!store || !tile_barrier(next_exchange_op(instr)))
            continue;
         nir_instr *last = lower_exchange_chain(&b, store, wave, owner);
         if (last) {
            progress = true;
            instr = last;
         }
      }
   }
   free(owner);
   return nir_progress(progress, b.impl, nir_metadata_control_flow);
}
