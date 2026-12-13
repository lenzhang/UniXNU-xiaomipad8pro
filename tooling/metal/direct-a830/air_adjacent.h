/* SPDX-License-Identifier: MIT */
#pragma once

#include "air_reads.h"

/* The driver stores the original byte length in the third dword
 * of each storage argument, even for compacted descriptor indices. */
static int
air_raw_slot(nir_def *size)
{
   if (!size || !nir_def_is_intrinsic(size) || size->num_components != 1 || size->bit_size != 32)
      return -1;
   nir_intrinsic_instr *ubo = nir_def_as_intrinsic(size);
   uint32_t offset;
   if (ubo->intrinsic != nir_intrinsic_load_ubo || nir_intrinsic_access(ubo) ||
       !air_literal(ubo->src[0].ssa, PIANO_DIRECT_AIR_STORAGE_UBO) ||
       !tile_literal(ubo->src[1].ssa, &offset) || offset % 16 != 8 ||
       offset / 16 >= PIANO_DIRECT_BINDINGS)
      return -1;
   return offset / 16;
}

static int
air_size_slot(nir_def *bytes)
{
   return air_literal(tile_operand(bytes, nir_op_iand, 1), ~3u) ?
          air_raw_slot(tile_operand(bytes, nir_op_iand, 0)) : -1;
}

/* ISAM eligibility already guarantees the first complete word. */
static bool
fold_first_word(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if ((alu->op != nir_op_uge && alu->op != nir_op_ult) || alu->def.num_components != 1 ||
       !air_literal(tile_operand(&alu->def, alu->op, 1), 4))
      return false;
   int slot = air_size_slot(tile_operand(&alu->def, alu->op, 0));
   if (slot < 0 || !(*(const uint32_t *)data & (1u << slot)))
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def_replace(&alu->def, nir_imm_bool(b, alu->op == nir_op_uge));
   return true;
}

/* A masked vector byte offset is either zero, or x with
 * x <= (length & ~3) - width and (length & ~3) >= width.
 * In both cases the second, unrounded length check is redundant
 * when this variant requires the first width bytes of this same slot.
 * Keep the original offset select and the result mask. */
struct air_prefix {
   uint32_t cached;
   uint8_t *words;
};

static bool
fold_vector_check(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->op != nir_op_iand || alu->def.bit_size != 1 || alu->def.num_components != 1)
      return false;
   nir_def *enough = tile_operand(&alu->def, nir_op_iand, 0);
   nir_def *fits = tile_operand(&alu->def, nir_op_iand, 1);
   nir_def *size = tile_operand(enough, nir_op_uge, 0);
   nir_def *end = tile_operand(fits, nir_op_uge, 0);
   nir_def *address = tile_operand(fits, nir_op_uge, 1);
   uint32_t width;
   if (!size || !tile_literal(tile_operand(enough, nir_op_uge, 1), &width) ||
       width < 8 || width > 16 || (width & 3) || tile_operand(end, nir_op_iadd, 0) != size ||
       !air_literal(tile_operand(end, nir_op_iadd, 1), 0u - width) ||
       !air_literal(tile_operand(address, nir_op_bcsel, 2), 0))
      return false;

   nir_def *guard = tile_operand(address, nir_op_bcsel, 0);
   nir_def *offset = tile_operand(address, nir_op_bcsel, 1);
   nir_def *full = tile_operand(guard, nir_op_iand, 0);
   nir_def *valid = tile_operand(guard, nir_op_iand, 1);
   nir_def *bytes = tile_operand(full, nir_op_uge, 0);
   nir_def *last = tile_operand(valid, nir_op_uge, 0);
   if (!offset || tile_operand(bytes, nir_op_iand, 0) != size ||
       !air_literal(tile_operand(full, nir_op_uge, 1), width) ||
       tile_operand(last, nir_op_iadd, 0) != bytes ||
       !air_literal(tile_operand(last, nir_op_iadd, 1), 0u - width) ||
       tile_operand(valid, nir_op_uge, 1) != offset)
      return false;
   struct air_prefix *prefix = data;
   int slot = air_size_slot(bytes);
   if (slot < 0 || !(prefix->cached & (1u << slot)))
      return false;
   prefix->words[slot] = MAX2(prefix->words[slot], width / 4);
   b->cursor = nir_before_instr(&alu->instr);
   nir_def_replace(&alu->def, nir_imm_true(b));
   return true;
}

/* Match a constant masked byte address after the AIR and storage passes.
 * Each check must be true when the engine supplies the recorded prefix.
 * The size comes from this descriptor's own uncompressed Metal slot. */
struct air_word {
   nir_intrinsic_instr *load;
   unsigned slot, byte;
   nir_def *guard;
};

static bool
air_constant_word(nir_intrinsic_instr *load, uint32_t cached, struct air_word *out)
{
   if (load->intrinsic != nir_intrinsic_load_ssbo || load->def.bit_size != 32 ||
       load->def.num_components != 1 || nir_intrinsic_offset_shift(load) ||
       nir_intrinsic_access(load) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER) ||
       nir_intrinsic_align_mul(load) < 4 || (nir_intrinsic_align_offset(load) & 3) ||
       !nir_def_is_intrinsic(load->src[0].ssa))
      return false;
   nir_intrinsic_instr *desc = nir_def_as_intrinsic(load->src[0].ssa);
   uint32_t idx;
   if (desc->intrinsic != nir_intrinsic_bindless_resource_ir3 ||
       nir_intrinsic_desc_set(desc) != PIANO_DIRECT_STORAGE_SET ||
       !tile_literal(desc->src[0].ssa, &idx) || idx >= util_bitcount(cached))
      return false;
   while (idx--)
      cached &= cached - 1;
   unsigned slot = ffs(cached) - 1;
   if (slot >= PIANO_DIRECT_BINDINGS)
      return false;
   nir_def *address = load->src[1].ssa;
   if (air_literal(address, 0)) {
      *out = (struct air_word){load, slot, 0, NULL};
      return true;
   }

   nir_def *guard = tile_operand(address, nir_op_bcsel, 0);
   uint32_t byte;
   if (!guard || !air_literal(tile_operand(address, nir_op_bcsel, 2), 0) ||
       !tile_literal(tile_operand(address, nir_op_bcsel, 1), &byte) ||
       byte % 4 || byte / 4 >= UINT8_MAX)
      return false;
   nir_def *bytes = tile_operand(guard, nir_op_uge, 0);
   if (bytes) {
      if (!air_literal(tile_operand(guard, nir_op_uge, 1), byte + 4))
         return false;
   } else {
      nir_def *enough = tile_operand(guard, nir_op_iand, 0);
      nir_def *fits = tile_operand(guard, nir_op_iand, 1);
      nir_def *last = tile_operand(fits, nir_op_uge, 0);
      bytes = tile_operand(enough, nir_op_uge, 0);
      if (!bytes || !air_literal(tile_operand(enough, nir_op_uge, 1), 4) ||
          tile_operand(last, nir_op_iadd, 0) != bytes ||
          !air_literal(tile_operand(last, nir_op_iadd, 1), ~3u) ||
          !air_literal(tile_operand(fits, nir_op_uge, 1), byte))
         return false;
   }
   if (air_size_slot(bytes) != (int)slot)
      return false;
   *out = (struct air_word){load, slot, byte, guard};
   return true;
}

/* Keep runs in one basic block. Use the earliest descriptor so the new
 * instruction dominates every use, even for out-of-order field reads.
 * Never bridge a hole or touch an extra word on a masked-off path. */
static bool
join_adjacent_words(nir_shader *nir, uint32_t cached, uint8_t *prefix)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   bool progress = false;
   nir_foreach_block(block, impl) {
      struct air_word words[64];
      unsigned count = 0;
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_intrinsic &&
             air_constant_word(nir_instr_as_intrinsic(instr), cached, &words[count]) &&
             ++count == ARRAY_SIZE(words))
            break;
      }
      /* Prefer the widest runs even when fields were read backwards. */
      for (unsigned width = 4; width >= 2; --width) {
         for (unsigned i = 0; i < count; ++i) {
            if (!words[i].load)
               continue;
            struct air_word *run[4] = {&words[i]};
            unsigned n = 1, first = i;
            for (; n < width; ++n) {
               for (unsigned j = 0; j < count; ++j) {
                  if (words[j].load && words[j].slot == words[i].slot &&
                      words[j].byte == words[i].byte + 4 * n) {
                     first = MIN2(first, j);
                     run[n] = &words[j];
                     break;
                  }
               }
               if (!run[n])
                  break;
            }
            if (n < width)
               continue;
            unsigned slot = words[i].slot;
            prefix[slot] = MAX2(prefix[slot], words[i].byte / 4 + n);
            b.cursor = nir_before_instr(&words[first].load->instr);
            nir_def *vec = nir_load_ssbo(&b, n, 32, words[first].load->src[0].ssa,
                                         nir_imm_int(&b, words[i].byte), .align_mul = 4,
                                         .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
            for (unsigned k = 0; k < n; ++k) {
               nir_def *value = &run[k]->load->def;
               if (run[k]->guard && air_result_guard(value) == run[k]->guard) {
                  nir_foreach_use(use, value) {
                     nir_alu_instr *sel = nir_instr_as_alu(nir_src_use_instr(use));
                     if (sel->def.num_components == 1)
                        value = &sel->def;
                     break;
                  }
               }
               nir_def_rewrite_uses(value, nir_channel(&b, vec, k));
               run[k]->load = NULL;
            }
            progress = true;
         }
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* Prove a one-byte step, optionally under a common row offset.
 * ~x is -x-1. Do not reassociate operations carrying wrap promises. */
static bool
air_byte_step(nir_def *side, nir_def *center, int delta, bool row)
{
   if (!side || !center || side->bit_size != 32 || center->bit_size != 32 ||
       !nir_def_is_alu(side) || nir_def_as_alu(side)->no_unsigned_wrap ||
       nir_def_as_alu(side)->no_signed_wrap)
      return false;
   nir_def *neg = tile_operand(center, nir_op_ineg, 0);
   if (delta == -1 && neg && tile_operand(side, nir_op_inot, 0) == neg &&
       !nir_def_as_alu(center)->no_signed_wrap && !nir_def_as_alu(center)->no_unsigned_wrap)
      return true;
   for (unsigned i = 0; i < 2; ++i) {
      nir_def *x = tile_operand(side, nir_op_iadd, i);
      nir_def *y = tile_operand(side, nir_op_iadd, 1 - i);
      if (x == center && air_literal(y, delta))
         return true;
      if (row && x && x == tile_operand(center, nir_op_iadd, i) &&
          !nir_def_as_alu(center)->no_signed_wrap && !nir_def_as_alu(center)->no_unsigned_wrap &&
          air_byte_step(y, tile_operand(center, nir_op_iadd, 1 - i), delta, false))
         return true;
   }
   return false;
}

/* Three adjacent bytes need at most two containing words. For center
 * byte x use x-1 unless x is word aligned, in which case use x+1.
 * The chosen pair is in the same dword even at 0 and UINT32_MAX.
 * Comparing both to the same truncated length therefore also chooses
 * word zero on exactly the same lanes. Preserve all extraction masks. */
static bool
reuse_middle_word(nir_shader *nir, uint32_t cached)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   bool progress = false;
   nir_foreach_block(block, impl) {
      struct byte_read {
         nir_def *value, *desc, *index, *bytes;
      } taps[32];
      unsigned count = 0;
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *load = nir_instr_as_intrinsic(instr);
         bool packed = false;
         if (!air_tap_word(load, cached, &packed) || !packed)
            continue;
         nir_def *safe = tile_operand(load->src[1].ssa, nir_op_iand, 0);
         nir_def *test = tile_operand(safe, nir_op_bcsel, 0);
         nir_def *index = tile_operand(test, nir_op_ult, 0);
         if (!index || index->bit_size != 32)
            continue;
         taps[count++] = (struct byte_read){&load->def, load->src[0].ssa, index,
                                            tile_operand(test, nir_op_ult, 1)};
         if (count == ARRAY_SIZE(taps))
            break;
      }
      for (unsigned i = 1; i + 1 < count; ++i) {
         struct byte_read *mid = &taps[i], *left = NULL, *right = NULL;
         if (!mid->value)
            continue;
         for (unsigned j = 0; j < count; ++j) {
            if (i == j || !taps[j].value || taps[j].desc != mid->desc || taps[j].bytes != mid->bytes)
               continue;
            if (j < i && air_byte_step(taps[j].index, mid->index, -1, true))
               left = &taps[j];
            if (j > i && air_byte_step(taps[j].index, mid->index, 1, true))
               right = &taps[j];
         }
         if (!left || !right)
            continue;

         b.cursor = nir_before_instr(nir_def_instr(mid->value));
         nir_def *next = nir_iadd_imm(&b, mid->index, 1);
         nir_def *safe = nir_bcsel(&b, nir_ult(&b, next, mid->bytes), next, nir_imm_int(&b, 0));
         nir_def *last = nir_load_ssbo(&b, 1, 32, mid->desc, nir_iand_imm(&b, safe, ~3u),
                                       .align_mul = 4, .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
         nir_def *aligned = nir_ieq_imm(&b, nir_iand_imm(&b, mid->index, 3), 0);
         nir_def_rewrite_uses(mid->value, nir_bcsel(&b, aligned, last, left->value));
         nir_def_rewrite_uses(right->value, last);
         left->value = mid->value = right->value = NULL;
         progress = true;
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* Direct's per-slot prefix also proves comparisons on the original
 * byte length or that length rounded down to a whole dword. */
static bool
fold_prefix_size(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->op != nir_op_uge || alu->def.num_components != 1)
      return false;
   nir_def *bytes = tile_operand(&alu->def, nir_op_uge, 0);
   uint32_t minimum;
   if (!bytes || !tile_literal(tile_operand(&alu->def, nir_op_uge, 1), &minimum))
      return false;
   uint32_t decrement = 0;
   if (tile_operand(bytes, nir_op_iadd, 0)) {
      if (!tile_literal(tile_operand(bytes, nir_op_iadd, 1), &decrement))
         return false;
      decrement = 0u - decrement;
      bytes = tile_operand(bytes, nir_op_iadd, 0);
   }
   int slot = air_size_slot(bytes);
   if (slot < 0)
      slot = air_raw_slot(bytes);
   struct air_prefix *prefix = data;
   if (slot < 0 || !prefix->words[slot] ||
       (uint64_t)minimum + decrement > 4u * prefix->words[slot])
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def_replace(&alu->def, nir_imm_true(b));
   return true;
}

static bool
promote_prefix(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct air_prefix *prefix = data;
   if (intr->intrinsic != nir_intrinsic_load_ssbo || intr->def.bit_size != 32 ||
       nir_intrinsic_offset_shift(intr) || nir_intrinsic_access(intr) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER) ||
       !nir_def_is_intrinsic(intr->src[0].ssa))
      return false;
   nir_intrinsic_instr *desc = nir_def_as_intrinsic(intr->src[0].ssa);
   uint32_t idx, byte;
   uint32_t mask = prefix->cached;
   if (desc->intrinsic != nir_intrinsic_bindless_resource_ir3 ||
       nir_intrinsic_desc_set(desc) != PIANO_DIRECT_STORAGE_SET ||
       !tile_literal(desc->src[0].ssa, &idx) || idx >= util_bitcount(mask) ||
       !tile_literal(intr->src[1].ssa, &byte) || (byte & 3))
      return false;
   for (unsigned k = 0; k < idx; k++)
      mask &= mask - 1;
   unsigned slot = ffs(mask) - 1;
   if (slot >= PIANO_DIRECT_BINDINGS || byte / 4 + intr->def.num_components > UINT8_MAX)
      return false;
   prefix->words[slot] = MAX2(prefix->words[slot], byte / 4 + intr->def.num_components);
   b->cursor = nir_before_block(nir_start_block(b->impl));
   nir_def *root = nir_bindless_resource_ir3(b, 32, nir_imm_int(b, idx), .desc_set = PIANO_DIRECT_STORAGE_SET);
   nir_def *load = nir_load_ssbo(b, intr->def.num_components, 32, root, nir_imm_int(b, byte),
                                .align_mul = 4, .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
   nir_def_replace(&intr->def, load);
   return true;
}
