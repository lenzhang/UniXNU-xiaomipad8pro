/* SPDX-License-Identifier: MIT */
#pragma once

#include "tile_lanes.h"

/* A simdgroup holds an 8 by 8 matrix two cells a thread, and a product brings each thread a row of the left
 * matrix and two columns of the right one: exchanges between lanes, then selects that put them in order.
 * MLX's and MPS's products load both matrices from threadgroup memory just before. What a lane sends is
 * then a cell every thread can read, and a row lies in one piece: one load of four words brings what took
 * a load, up to seven exchanges and the selects.
 *
 * Which cell a value is depends on the thread's number alone, so follow it for every thread instead of
 * recognizing the shape of the network. Reading the cell instead of asking the lane that read it gives the
 * same bits as long as nothing writes threadgroup memory between two barriers round the loads: a thread
 * that wrote a cell others read there would race with them, but for its own reads, which the lanes would
 * send on. So any write there keeps the exchanges. */

/* One half of a value: a byte address in threadgroup memory, or zero bits. */
#define TILE_ZERO UINT32_MAX
struct tile_cell { uint32_t half[2]; };

struct tile_value {
   struct tile_cell *of; /* [thread * components + component]; NULL: not known */
   bool widened;         /* the 32-bit float of the half-precision one in half[0] */
   bool moved;           /* came through an exchange */
};

struct tile_rows {
   struct thread_lists *lists;
   struct tile_value *values; /* by def index, and only of the stretch between barriers being looked at: what
                                 an earlier one loaded may have been written since */
   uint64_t left;             /* cells that may still be allocated */
};

static bool
tile_int(const struct tile_rows *rows, nir_def *def, unsigned component, unsigned thread, uint32_t *value)
{
   if (def->index >= rows->lists->defs)
      return false;
   const struct thread_list *list = &rows->lists->of[def->index];
   if (list->order != THREAD_ANY && list->order != THREAD_WAVE)
      return false;
   const nir_const_value v = list->values[(list->order == THREAD_ANY ? 0 : thread) * def->num_components + component];
   *value = def->bit_size == 1 ? v.b : nir_const_value_as_uint(v, def->bit_size);
   return true;
}

static bool
tile_source(const struct tile_rows *rows, nir_def *def, unsigned component, unsigned thread, struct tile_cell *cell)
{
   uint32_t value;
   if (def->index < rows->lists->defs && rows->values[def->index].of) {
      *cell = rows->values[def->index].of[thread * def->num_components + component];
      return true;
   }
   *cell = (struct tile_cell){{TILE_ZERO, TILE_ZERO}};
   return tile_int(rows, def, component, thread, &value) && !value;
}

static bool
follow_tile_alu(const struct tile_rows *rows, nir_alu_instr *alu, unsigned thread, struct tile_cell *out)
{
   struct tile_cell a, b;
   uint32_t n;
#define SOURCE(i, cell) tile_source(rows, alu->src[i].src.ssa, alu->src[i].swizzle[0], thread, cell)
#define INT(i, value) tile_int(rows, alu->src[i].src.ssa, alu->src[i].swizzle[0], thread, value)
   switch (alu->op) {
   case nir_op_mov:
   case nir_op_f2f32:
   case nir_op_u2u32:
      return SOURCE(0, out);
   case nir_op_u2u16:
   case nir_op_unpack_32_2x16_split_x:
   case nir_op_unpack_32_2x16_split_y:
      if (!SOURCE(0, &a))
         return false;
      *out = (struct tile_cell){{a.half[alu->op == nir_op_unpack_32_2x16_split_y], TILE_ZERO}};
      return true;
   case nir_op_ishl:
   case nir_op_ushr:
      if (!SOURCE(0, &a) || !INT(1, &n) || (n & 15) || alu->def.bit_size != 32)
         return false;
      *out = !(n & 16) ? a : alu->op == nir_op_ishl ? (struct tile_cell){{TILE_ZERO, a.half[0]}} :
                                                      (struct tile_cell){{a.half[1], TILE_ZERO}};
      return true;
   case nir_op_iand:
      for (unsigned i = 0; i < 2; ++i) {
         if (!INT(i, &n) || !SOURCE(!i, &a))
            continue;
         for (unsigned h = 0; h < 2; ++h) {
            const uint32_t part = n >> 16 * h & 0xffff;
            if (part && part != 0xffff)
               return false;
            out->half[h] = part ? a.half[h] : TILE_ZERO;
         }
         return true;
      }
      return false;
   case nir_op_ior:
      if (!SOURCE(0, &a) || !SOURCE(1, &b))
         return false;
      for (unsigned h = 0; h < 2; ++h) {
         if (a.half[h] != TILE_ZERO && b.half[h] != TILE_ZERO)
            return false;
         out->half[h] = a.half[h] == TILE_ZERO ? b.half[h] : a.half[h];
      }
      return true;
   case nir_op_bcsel:
      return INT(0, &n) && SOURCE(n ? 1 : 2, out);
   default:
      return false;
   }
#undef SOURCE
#undef INT
}

static void
follow_tile_value(struct tile_rows *rows, nir_instr *instr, uint32_t shared_size)
{
   const struct thread_lists *lists = rows->lists;
   nir_def *def = nir_instr_def(instr);
   if (!def || def->index >= lists->defs || (def->bit_size != 32 && def->bit_size != 16))
      return;
   struct tile_value value = {0};
   nir_intrinsic_instr *intr = instr->type == nir_instr_type_intrinsic ? nir_instr_as_intrinsic(instr) : NULL;
   if (def->num_components != 1 && (!intr || intr->intrinsic != nir_intrinsic_load_shared))
      return;
   nir_alu_instr *alu = instr->type == nir_instr_type_alu ? nir_instr_as_alu(instr) : NULL;
   if (alu) {
      /* The bits of a widened float are no cell's; it can only be chosen among others of its kind. */
      bool plain = false, widened = false;
      for (unsigned i = alu->op == nir_op_bcsel; i < nir_op_infos[alu->op].num_inputs; ++i) {
         nir_def *src = alu->src[i].src.ssa;
         const struct tile_value *from = src->index < lists->defs ? &rows->values[src->index] : NULL;
         const bool known = from && from->of;
         widened |= known && from->widened;
         plain |= !known || !from->widened;
         value.moved |= known && from->moved;
         value.of = known ? from->of : value.of;
      }
      if (!value.of || (widened && (plain || (alu->op != nir_op_bcsel && alu->op != nir_op_mov))) ||
          (alu->op == nir_op_f2f32 && alu->src[0].src.ssa->bit_size != 16))
         return;
      value.widened = widened || alu->op == nir_op_f2f32;
   } else if (!intr || (intr->intrinsic != nir_intrinsic_load_shared && intr->intrinsic != nir_intrinsic_shuffle_xor)) {
      return;
   }
   const uint32_t cells = lists->threads * def->num_components;
   if (rows->left < cells || !(value.of = ralloc_array(rows->values, struct tile_cell, cells)))
      return;
   rows->left -= cells;
   nir_def *from = intr ? intr->src[0].ssa : NULL;
   uint32_t distance = 0;
   if (intr && intr->intrinsic == nir_intrinsic_shuffle_xor) {
      if (!nir_src_is_const(intr->src[1]) || (distance = nir_src_as_uint(intr->src[1])) >= lists->wave ||
          from->index >= lists->defs || !rows->values[from->index].of)
         return;
      value.widened = rows->values[from->index].widened;
      value.moved = true;
   }
   for (unsigned t = 0; t < lists->threads; ++t) {
      uint32_t at;
      if (alu) {
         if (!follow_tile_alu(rows, alu, t, &value.of[t]))
            return;
      } else if (intr->intrinsic == nir_intrinsic_shuffle_xor) {
         value.of[t] = rows->values[from->index].of[t ^ distance];
      } else {
         if (!tile_int(rows, from, 0, t, &at))
            return;
         at += nir_intrinsic_base(intr);
         const unsigned bytes = def->bit_size / 8;
         if (at % bytes || at >= shared_size || def->num_components * bytes > shared_size - at)
            return;
         for (unsigned c = 0; c < def->num_components; ++c, at += bytes)
            value.of[t * def->num_components + c] = (struct tile_cell){{at, bytes == 4 ? at + 2 : TILE_ZERO}};
      }
   }
   rows->values[def->index] = value;
}

/* What an instruction does to threadgroup memory's order. */
enum tile_order { TILE_NOTHING, TILE_WRITE, TILE_BARRIER };

static enum tile_order
tile_order(nir_instr *instr)
{
   if (instr->type == nir_instr_type_call)
      return TILE_WRITE;
   if (instr->type != nir_instr_type_intrinsic)
      return TILE_NOTHING;
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   switch (intr->intrinsic) {
   case nir_intrinsic_barrier:
      return nir_intrinsic_execution_scope(intr) >= SCOPE_SUBGROUP && nir_intrinsic_memory_scope(intr) >= SCOPE_SUBGROUP &&
             (nir_intrinsic_memory_modes(intr) & nir_var_mem_shared) ? TILE_BARRIER : TILE_NOTHING;
   case nir_intrinsic_store_shared:
   case nir_intrinsic_shared_atomic:
   case nir_intrinsic_shared_atomic_swap:
      return TILE_WRITE;
   default:
      return TILE_NOTHING;
   }
}

/* Every way from here to a barrier, or to the program's end, is free of writes. */
static bool
tile_quiet(nir_block *block, bool forward, BITSET_WORD *seen)
{
   if (BITSET_TEST(seen, block->index))
      return true;
   BITSET_SET(seen, block->index);
   if (forward) {
      nir_foreach_instr(instr, block) {
         const enum tile_order order = tile_order(instr);
         if (order != TILE_NOTHING)
            return order == TILE_BARRIER;
      }
      for (unsigned i = 0; i < ARRAY_SIZE(block->successors); ++i)
         if (block->successors[i] && !tile_quiet(block->successors[i], true, seen))
            return false;
      return true;
   }
   nir_foreach_instr_reverse(instr, block) {
      const enum tile_order order = tile_order(instr);
      if (order != TILE_NOTHING)
         return order == TILE_BARRIER;
   }
   nir_foreach_pred(from, block)
      if (!tile_quiet(from, false, seen))
         return false;
   return true;
}

static bool
tile_neighbours_quiet(nir_function_impl *impl, nir_block *block, bool forward)
{
   nir_metadata_require(impl, nir_metadata_block_index);
   BITSET_WORD *seen = rzalloc_array(NULL, BITSET_WORD, BITSET_WORDS(impl->num_blocks + 1));
   bool quiet = true;
   if (forward) {
      for (unsigned i = 0; i < ARRAY_SIZE(block->successors); ++i)
         quiet = quiet && (!block->successors[i] || tile_quiet(block->successors[i], true, seen));
   } else {
      nir_foreach_pred(from, block)
         quiet = quiet && tile_quiet(from, false, seen);
   }
   ralloc_free(seen);
   return quiet;
}

/* A value of the network that something outside it reads. */
struct tile_sink {
   nir_def *def;
   unsigned group;
   int32_t offset; /* of its cell from the group's */
};

struct tile_group {
   const struct tile_cell *cells; /* the first sink's */
   unsigned half, sinks, loads;
   unsigned unit; /* a load's reach: 16 bytes, or the 8 or 4 every thread's cell lies alike in */
};

/* TILE_REACH is also what the immediate of a load reaches. The cells are 32 MiB. */
enum { TILE_SINKS = 1024, TILE_GROUPS = 16, TILE_REACH = 4096, TILE_CELLS = 1 << 22, TILE_BLOCKS = 1024 };

/* The address of `group`'s lowest word less its value for thread 0, as a sum over the bits of the thread's
 * number: rows and columns of a tile are bit fields of it. Null where it is no such sum, or where a thread's
 * is below thread 0's: the load would add the difference to its immediate without wrapping. */
static nir_def *
tile_address(nir_builder *b, const struct thread_lists *lists, const struct tile_group *group)
{
   const unsigned bits = util_logbase2_ceil(lists->threads), lanes = util_logbase2(lists->wave);
   uint32_t weight[10];
   if (bits > ARRAY_SIZE(weight) || !util_is_power_of_two_nonzero(lists->threads))
      return NULL;
   const uint32_t first = group->cells[0].half[group->half];
   for (unsigned i = 0; i < bits; ++i)
      weight[i] = group->cells[1u << i].half[group->half] - first;
   for (unsigned t = 0; t < lists->threads; ++t) {
      uint32_t sum = first;
      u_foreach_bit(i, t)
         sum += weight[i];
      if (sum != group->cells[t].half[group->half] || sum < first)
         return NULL;
   }
   b->cursor = nir_before_impl(b->impl);
   nir_def *lane = nir_load_subgroup_invocation(b), *wave = bits > lanes ? nir_load_subgroup_id(b) : NULL;
   nir_def *sum = nir_imm_int(b, 0);
   for (unsigned i = 0, end; i < bits; i = end) {
      /* Neighbouring bits of doubling weight are one factor. */
      const unsigned limit = i < lanes ? lanes : bits, at = i < lanes ? i : i - lanes;
      for (end = i + 1; end < MIN2(limit, bits) && weight[end] == weight[end - 1] * 2; ++end)
         ;
      if (weight[i])
         sum = nir_iadd(b, sum, nir_imul_imm(b, nir_iand_imm(b, nir_ushr_imm(b, i < lanes ? lane : wave, at),
                                                             BITFIELD_MASK(end - i)), weight[i]));
   }
   return sum;
}

/* The exchanges between instructions `first` and `last` of a block, with no write or barrier among them. */
static bool
read_rows_between(nir_builder *b, struct tile_rows *rows, nir_instr *first, nir_instr *last, uint32_t shared_size)
{
   const struct thread_lists *lists = rows->lists;
   struct tile_group groups[TILE_GROUPS] = {0};
   unsigned count = 0, used = 0;
   bool progress = false, moved = false;
   for (nir_instr *i = first;; i = nir_instr_next(i)) {
      moved |= i->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(i)->intrinsic == nir_intrinsic_shuffle_xor;
      if (i == last)
         break;
   }
   if (!moved)
      return false;
   rows->values = rzalloc_array(NULL, struct tile_value, lists->defs);
   rows->left = TILE_CELLS;
   struct tile_sink *sinks = ralloc_array(rows->values, struct tile_sink, TILE_SINKS);
   for (nir_instr *i = first;; i = nir_instr_next(i)) {
      follow_tile_value(rows, i, shared_size);
      nir_def *def = nir_instr_def(i);
      const struct tile_value *value = def && def->index < lists->defs ? &rows->values[def->index] : NULL;
      if (value && value->of && value->moved && def->bit_size == 32) {
         bool outside = false;
         nir_foreach_use_including_if(use, def) {
            nir_instr *user = nir_src_is_if(use) ? NULL : nir_src_use_instr(use);
            outside |= !user || user->block != i->block ||
                       !((user->type == nir_instr_type_alu && nir_instr_as_alu(user)->op == nir_op_bcsel) ||
                         (user->type == nir_instr_type_intrinsic &&
                          nir_instr_as_intrinsic(user)->intrinsic == nir_intrinsic_shuffle_xor));
         }
         /* A whole word, or the one half the other half of which is zero, the same for every thread. */
         const struct tile_cell *cell = value->of;
         const bool word = cell[0].half[0] != TILE_ZERO && cell[0].half[1] != TILE_ZERO;
         const unsigned half = cell[0].half[0] == TILE_ZERO;
         bool same = outside && cell[0].half[half] != TILE_ZERO && !(value->widened && (half || word));
         for (unsigned t = 0; same && t < lists->threads; ++t)
            same = cell[t].half[half] != TILE_ZERO &&
                   cell[t].half[half] % 4 == cell[0].half[half] % 4 &&
                   (word ? cell[t].half[0] % 4 == 0 && cell[t].half[1] == cell[t].half[0] + 2 :
                           cell[t].half[!half] == TILE_ZERO);
         unsigned g = 0;
         for (; same && g < used; ++g) {
            const int32_t offset = cell[0].half[half] - groups[g].cells[0].half[groups[g].half];
            bool apart = abs(offset) >= TILE_REACH;
            for (unsigned t = 1; !apart && t < lists->threads; ++t)
               apart = (int32_t)(cell[t].half[half] - groups[g].cells[t].half[groups[g].half]) != offset;
            if (!apart)
               break;
         }
         if (same && g < TILE_GROUPS && count < TILE_SINKS) {
            if (g == used)
            {
               unsigned unit = 16;
               for (unsigned t = 0; t < lists->threads; ++t)
                  while (cell[t].half[half] % unit != cell[0].half[half] % unit)
                     unit /= 2;
               groups[used++] = (struct tile_group){.cells = cell, .half = half, .unit = unit};
            }
            sinks[count++] = (struct tile_sink){def, g, (int32_t)(cell[0].half[half] - groups[g].cells[0].half[groups[g].half])};
            groups[g].sinks++;
         }
      }
      if (i == last)
         break;
   }

   /* Pieces of 16 bytes at multiples of 16, which ir3 keeps every wide load to, or of 8 and 4. */
   for (unsigned g = 0; g < used; ++g) {
      struct tile_group *group = &groups[g];
      const uint32_t start = group->cells[0].half[group->half];
      const unsigned unit = group->unit;
      BITSET_DECLARE(pieces, 2 * TILE_REACH / 4 + 4) = {0};
      nir_def *load[2 * TILE_REACH / 4 + 4] = {0};
      uint8_t words[2 * TILE_REACH / 4 + 4] = {0}; /* of each piece, those a sink needs */
      const int32_t floor = (int32_t)(start & ~15u) - TILE_REACH;
      for (unsigned i = 0; i < count; ++i)
         if (sinks[i].group == g) {
            const uint32_t at = (int32_t)start + sinks[i].offset - floor;
            BITSET_SET(pieces, at / unit);
            words[at / unit] |= 1 << at % unit / 4;
         }
      group->loads = BITSET_COUNT(pieces);
      /* Worth it where a load brings what several exchanges did: a row, or the two halves of one word that
       * MLX's attention widens before it sends them. */
      if (group->sinks < 2 * group->loads)
         continue;
      nir_def *base = tile_address(b, lists, group);
      if (!base)
         continue;
      for (unsigned i = 0; i < count; ++i) {
         if (sinks[i].group != g)
            continue;
         nir_def *def = sinks[i].def;
         const uint32_t at = start + sinks[i].offset;
         const unsigned piece = ((int32_t)at - floor) / unit;
         b->cursor = nir_before_instr(nir_def_instr(def));
         /* One word, two in one half, or all four. */
         const unsigned need = words[piece], low = ffs(need) - 1;
         const unsigned size = util_is_power_of_two_nonzero(need) ? 1 : need == 3 || need == 12 ? 2 : 4;
         const unsigned skip = size == 4 ? 0 : low;
         if (!load[piece]) { /* the first sink of a piece is before its others */
            const uint32_t row = (at & ~(unit - 1)) + 4 * skip, near = row % TILE_REACH;
            load[piece] = nir_load_shared(b, size, 32, nir_iadd_imm(b, base, row - near), .base = near,
                                          .align_mul = unit, .align_offset = 4 * skip);
         }
         nir_def *word = nir_channel(b, load[piece], at % unit / 4 - skip), *cell = word;
         const struct tile_value *value = &rows->values[def->index];
         const bool whole = value->of[0].half[0] != TILE_ZERO && value->of[0].half[1] != TILE_ZERO;
         if (value->widened)
            cell = nir_f2f32(b, at & 2 ? nir_unpack_32_2x16_split_y(b, word) : nir_unpack_32_2x16_split_x(b, word));
         else if (!whole && group->half != (at >> 1 & 1))
            cell = group->half ? nir_ishl_imm(b, word, 16) : nir_ushr_imm(b, word, 16);
         else if (!whole)
            cell = nir_iand_imm(b, word, group->half ? 0xffff0000 : 0xffff);
         nir_def_rewrite_uses(def, cell);
         progress = true;
      }
   }
   ralloc_free(rows->values);
   return progress;
}

static bool
block_exchanges(nir_block *block)
{
   nir_foreach_instr(instr, block)
      if (instr->type == nir_instr_type_intrinsic &&
          nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_shuffle_xor)
         return true;
   return false;
}

static bool
impl_exchanges(nir_function_impl *impl)
{
   nir_foreach_block(block, impl)
      if (block_exchanges(block))
         return true;
   return false;
}

static bool
read_tile_rows(nir_shader *nir, unsigned wave)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_metadata_require(impl, nir_metadata_block_index);
   struct thread_lists lists;
   if (!impl_exchanges(impl) || impl->num_blocks > TILE_BLOCKS || !list_thread_values(nir, wave, &lists))
      return false;
   struct tile_rows rows = {.lists = &lists};
   nir_builder b = nir_builder_create(impl);
   bool progress = false;
   nir_foreach_block(block, impl) {
      if (!block_exchanges(block))
         continue;
      nir_instr *first = nir_block_first_instr(block);
      bool quiet = first && tile_neighbours_quiet(impl, block, false);
      while (first) {
         nir_instr *last = NULL, *next = first;
         for (; next && tile_order(next) == TILE_NOTHING; next = nir_instr_next(next))
            last = next;
         nir_instr *resume = next ? nir_instr_next(next) : NULL;
         if (last && quiet && (next ? tile_order(next) == TILE_BARRIER : tile_neighbours_quiet(impl, block, true)))
            progress |= read_rows_between(&b, &rows, first, last, nir->info.shared_size);
         quiet = next && tile_order(next) == TILE_BARRIER;
         first = resume;
      }
   }
   ralloc_free(lists.of);
   return nir_progress(progress, impl, nir_metadata_control_flow);
}
