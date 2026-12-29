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

static int
air_cached_slot(nir_intrinsic_instr *load, uint32_t cached)
{
   if (load->intrinsic != nir_intrinsic_load_ssbo || load->def.bit_size != 32 ||
       load->def.num_components != 1 || nir_intrinsic_offset_shift(load) ||
       nir_intrinsic_access(load) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER) ||
       nir_intrinsic_align_mul(load) < 4 || (nir_intrinsic_align_offset(load) & 3) ||
       !nir_def_is_intrinsic(load->src[0].ssa))
      return -1;
   nir_intrinsic_instr *desc = nir_def_as_intrinsic(load->src[0].ssa);
   uint32_t idx;
   if (desc->intrinsic != nir_intrinsic_bindless_resource_ir3 ||
       nir_intrinsic_desc_set(desc) != PIANO_DIRECT_STORAGE_SET ||
       !tile_literal(desc->src[0].ssa, &idx) || idx >= util_bitcount(cached))
      return -1;
   while (idx--)
      cached &= cached - 1;
   unsigned slot = ffs(cached) - 1;
   return slot < PIANO_DIRECT_BINDINGS ? (int)slot : -1;
}

static bool
air_constant_word(nir_intrinsic_instr *load, uint32_t cached, struct air_word *out)
{
   int slot = air_cached_slot(load, cached);
   if (slot < 0)
      return false;
   nir_def *address = load->src[1].ssa;
   if (air_literal(address, 0)) {
      *out = (struct air_word){load, (unsigned)slot, 0, NULL};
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
   if (air_size_slot(bytes) != slot)
      return false;
   *out = (struct air_word){load, (unsigned)slot, byte, guard};
   return true;
}

/* Match a guarded runtime-base dword load whose guard proves a monotone,
 * wrap-free byte window [limit_lo, limit_end) on the same descriptor slot
 * and runtime base SSA. False lanes fall back to word zero, so every
 * consumer must mask the result with the same guard unless an enclosing
 * then-branch already proves the window for every executing lane. */
struct air_window {
   nir_intrinsic_instr *load;
   nir_def *base, *guard, *replace;
   unsigned slot;
   uint32_t byte, limit_lo, enough, span;
   uint64_t limit_end;
   bool raw_size, strict_ult, pure_guard, dom_guard, remask;
};

static uint32_t
air_zero_low_bits(nir_def *def)
{
   uint32_t k;
   if (tile_literal(tile_operand(def, nir_op_ishl, 1), &k) && k < 32)
      return k ? (1u << k) - 1u : 0u;
   for (unsigned i = 0; i < 2; ++i) {
      if (tile_literal(tile_operand(def, nir_op_imul, i), &k) && k)
         return (k & (0u - k)) - 1u;
      if (tile_literal(tile_operand(def, nir_op_iand, i), &k))
         return ~k;
   }
   return 0;
}

static bool
air_base_offset(nir_def *expr, nir_def **base, uint32_t *byte)
{
   if (!expr || expr->bit_size != 32 || expr->num_components != 1)
      return false;
   uint64_t total = 0;
   nir_def *cur = expr;
   for (unsigned depth = 0; depth < 4; ++depth) {
      nir_def *next = NULL;
      uint32_t c = 0;
      if (nir_def_is_alu(cur)) {
         nir_op op = nir_def_as_alu(cur)->op;
         if (op == nir_op_iadd) {
            for (unsigned i = 0; i < 2; ++i) {
               if (tile_literal(tile_operand(cur, nir_op_iadd, i), &c)) {
                  next = tile_operand(cur, nir_op_iadd, 1 - i);
                  break;
               }
            }
         } else if (op == nir_op_ior) {
            for (unsigned i = 0; i < 2; ++i) {
               if (tile_literal(tile_operand(cur, nir_op_ior, i), &c)) {
                  nir_def *cand = tile_operand(cur, nir_op_ior, 1 - i);
                  if (cand && !(c & ~air_zero_low_bits(cand))) {
                     next = cand;
                     break;
                  }
               }
            }
         }
      }
      if (!next || total + c > UINT32_MAX)
         break;
      total += c;
      cur = next;
   }
   if (total % 4 || nir_def_is_const(cur))
      return false;
   *base = cur;
   *byte = (uint32_t)total;
   return true;
}

static bool
air_limit_kind(nir_def *lim, unsigned slot, bool *raw_size)
{
   if (air_size_slot(lim) == (int)slot) {
      *raw_size = false;
      return true;
   }
   if (air_raw_slot(lim) == (int)slot) {
      *raw_size = true;
      return true;
   }
   return false;
}

static bool
air_result_masked(nir_def *value, nir_def *guard)
{
   bool seen = false;
   nir_foreach_use_including_if(src, value) {
      if (nir_src_is_if(src) || nir_src_use_instr(src)->type != nir_instr_type_alu)
         return false;
      nir_alu_instr *sel = nir_instr_as_alu(nir_src_use_instr(src));
      if (sel->op != nir_op_bcsel || sel->def.num_components != 1 ||
          src != &sel->src[1].src || tile_operand(&sel->def, nir_op_bcsel, 0) != guard)
         return false;
      seen = true;
   }
   return seen;
}

static bool
air_window_guard(nir_def *guard, unsigned slot, nir_def *base, uint32_t byte,
                 struct air_window *out)
{
   if (!guard || guard->bit_size != 1 || guard->num_components != 1)
      return false;
   nir_def *conj[16], *stack[16];
   unsigned nconj = 0, sp = 0;
   stack[sp++] = guard;
   while (sp) {
      nir_def *cur = stack[--sp];
      nir_def *lhs = tile_operand(cur, nir_op_iand, 0);
      nir_def *rhs = tile_operand(cur, nir_op_iand, 1);
      if (lhs && rhs && sp + 2 <= ARRAY_SIZE(stack) && nconj + sp + 2 <= ARRAY_SIZE(conj)) {
         stack[sp++] = rhs;
         stack[sp++] = lhs;
      } else if (nconj < ARRAY_SIZE(conj)) {
         conj[nconj++] = cur;
      } else {
         return false;
      }
   }

   uint32_t enough_bytes = 0, enough_raw = 0;
   uint32_t exact_bytes = 0, exact_raw = 0;
   for (unsigned i = 0; i < nconj; ++i) {
      nir_def *lim = tile_operand(conj[i], nir_op_uge, 0);
      uint32_t e = 0;
      if (lim && tile_literal(tile_operand(conj[i], nir_op_uge, 1), &e)) {
         bool raw = false;
         if (air_limit_kind(lim, slot, &raw)) {
            enough_raw = MAX2(enough_raw, e);
            enough_bytes = MAX2(enough_bytes, raw ? (e & ~3u) : e);
            if (raw)
               exact_raw = MAX2(exact_raw, e);
            else
               exact_bytes = MAX2(exact_bytes, e);
         }
      } else if (tile_literal(tile_operand(conj[i], nir_op_ult, 0), &e) && e < UINT32_MAX) {
         lim = tile_operand(conj[i], nir_op_ult, 1);
         bool raw = false;
         if (air_limit_kind(lim, slot, &raw)) {
            uint32_t min_e = e + 1;
            enough_raw = MAX2(enough_raw, min_e);
            enough_bytes = MAX2(enough_bytes, raw ? (min_e & ~3u) : min_e);
            if (raw)
               exact_raw = MAX2(exact_raw, min_e);
            else
               exact_bytes = MAX2(exact_bytes, min_e);
         }
      }
   }

   bool found = false;
   for (unsigned i = 0; i < nconj; ++i) {
      nir_def *c = conj[i];
      bool strict = false, raw = false;
      nir_def *last = NULL, *check = NULL;
      if ((last = tile_operand(c, nir_op_uge, 0)) != NULL &&
          (check = tile_operand(c, nir_op_uge, 1)) != NULL) {
         strict = false;
      } else if ((check = tile_operand(c, nir_op_ult, 0)) != NULL &&
                 (last = tile_operand(c, nir_op_ult, 1)) != NULL) {
         strict = true;
      } else {
         continue;
      }

      nir_def *lim = NULL;
      uint32_t neg_w = 0, span = 0;
      for (unsigned k = 0; k < 2; ++k) {
         if (tile_literal(tile_operand(last, nir_op_iadd, k), &neg_w) && neg_w) {
            nir_def *cand = tile_operand(last, nir_op_iadd, 1 - k);
            if (cand && air_limit_kind(cand, slot, &raw)) {
               lim = cand;
               break;
            }
         }
      }
      if (lim) {
         uint32_t d = 0u - neg_w;
         uint32_t min_lim = raw ? enough_raw : enough_bytes;
         if (min_lim < d)
            continue;
         if (!strict) {
            span = d;
         } else if (!raw && !(d % 4) && (air_zero_low_bits(base) & 3u) == 3u &&
                    d <= UINT32_MAX - 4) {
            span = d + 4;
         } else if (d < UINT32_MAX) {
            span = d + 1;
         } else {
            continue;
         }
      } else if (!strict && air_limit_kind(last, slot, &raw)) {
         nir_def *inner = NULL;
         uint32_t w = 0;
         for (unsigned k = 0; k < 2; ++k) {
            if (tile_literal(tile_operand(check, nir_op_iadd, k), &w) && w) {
               inner = tile_operand(check, nir_op_iadd, 1 - k);
               break;
            }
         }
         if (!inner)
            continue;
         bool nowrap = false;
         for (unsigned j = 0; j < nconj; ++j) {
            if (tile_operand(conj[j], nir_op_uge, 0) == check &&
                tile_operand(conj[j], nir_op_uge, 1) == inner) {
               nowrap = true;
               break;
            }
         }
         if (!nowrap)
            continue;
         check = inner;
         span = w;
      } else {
         continue;
      }

      nir_def *gbase;
      uint32_t gbyte;
      if (span < 8 || !air_base_offset(check, &gbase, &gbyte) || gbase != base)
         continue;
      uint64_t end = (uint64_t)gbyte + span;
      if (gbyte > byte || (uint64_t)byte + 4 > end)
         continue;
      if (!found || end > out->limit_end) {
         uint32_t exact = raw ? exact_raw : exact_bytes;
         out->limit_lo = gbyte;
         out->limit_end = end;
         out->enough = raw ? enough_raw : enough_bytes;
         out->span = span;
         out->raw_size = raw;
         out->strict_ult = strict;
         out->pure_guard = (nconj == 2 && lim != NULL && exact == out->enough);
         found = true;
      }
   }
   return found;
}

static bool
air_word_shift_tautology(nir_def *cond)
{
   nir_def *sh = NULL;
   if (air_literal(tile_operand(cond, nir_op_uge, 0), UINT32_MAX >> 2))
      sh = tile_operand(cond, nir_op_uge, 1);
   else if (air_literal(tile_operand(cond, nir_op_ult, 1), (UINT32_MAX >> 2) + 1))
      sh = tile_operand(cond, nir_op_ult, 0);
   if (sh && tile_operand(sh, nir_op_bcsel, 1) && air_literal(tile_operand(sh, nir_op_bcsel, 2), 0))
      sh = tile_operand(sh, nir_op_bcsel, 1);
   return sh && sh->bit_size == 32 && air_literal(tile_operand(sh, nir_op_ushr, 1), 2);
}

static bool
air_pure_word_guard(nir_def *guard, unsigned slot, nir_def *offset, bool dom_raw)
{
   if (!guard || guard->bit_size != 1 || guard->num_components != 1)
      return false;
   for (unsigned i = 0; i < 2; ++i) {
      nir_def *a = tile_operand(guard, nir_op_iand, i);
      nir_def *b = tile_operand(guard, nir_op_iand, 1 - i);
      if (a && b && air_word_shift_tautology(a)) {
         guard = b;
         break;
      }
   }
   if (tile_operand(guard, nir_op_ult, 0) == offset) {
      nir_def *lim = tile_operand(guard, nir_op_ult, 1);
      bool raw = false;
      return air_limit_kind(lim, slot, &raw) && (raw || !dom_raw);
   }
   for (unsigned i = 0; i < 2; ++i) {
      nir_def *enough = tile_operand(guard, nir_op_iand, i);
      nir_def *fits = tile_operand(guard, nir_op_iand, 1 - i);
      if (!enough || !fits)
         continue;
      nir_def *lim = tile_operand(enough, nir_op_uge, 0);
      nir_def *last = tile_operand(fits, nir_op_uge, 0);
      bool raw = false;
      if (!lim || !air_literal(tile_operand(enough, nir_op_uge, 1), 4) ||
          !air_limit_kind(lim, slot, &raw) || (!raw && dom_raw) ||
          tile_operand(fits, nir_op_uge, 1) != offset)
         continue;
      for (unsigned k = 0; k < 2; ++k) {
         if (tile_operand(last, nir_op_iadd, k) == lim &&
             air_literal(tile_operand(last, nir_op_iadd, 1 - k), ~3u))
            return true;
      }
   }
   return false;
}

static nir_def *
air_enclosing_window(nir_block *block, unsigned slot, nir_def *base, uint32_t byte,
                     struct air_window *out)
{
   for (nir_cf_node *node = &block->cf_node;
        node->parent && node->parent->type != nir_cf_node_function;
        node = node->parent) {
      if (node->parent->type != nir_cf_node_if)
         continue;
      nir_if *branch = nir_cf_node_as_if(node->parent);
      bool in_then = false;
      foreach_list_typed(nir_cf_node, child, node, &branch->then_list) {
         if (child == node) {
            in_then = true;
            break;
         }
      }
      if (in_then && air_window_guard(branch->condition.ssa, slot, base, byte, out))
         return branch->condition.ssa;
   }
   return NULL;
}

static bool
air_window_word(nir_intrinsic_instr *load, uint32_t cached, struct air_window *out)
{
   int slot = air_cached_slot(load, cached);
   if (slot < 0)
      return false;
   nir_def *address = load->src[1].ssa;
   nir_def *replace = NULL;

   /* Unwrap Direct's redundant four-byte storage check around a masked
    * runtime address when tile_reads selected address clamping. */
   nir_def *outer_guard = tile_operand(address, nir_op_bcsel, 0);
   nir_def *inner_addr = tile_operand(address, nir_op_bcsel, 1);
   bool merged_mask = false;
   if (outer_guard && inner_addr && air_literal(tile_operand(address, nir_op_bcsel, 2), 0) &&
       tile_operand(inner_addr, nir_op_bcsel, 0) &&
       air_pure_word_guard(outer_guard, (unsigned)slot, inner_addr, true)) {
      nir_def *inner_guard = tile_operand(inner_addr, nir_op_bcsel, 0);
      nir_def *res_guard = air_result_guard(&load->def);
      bool exact_outer = res_guard == outer_guard;
      bool combined = !exact_outer && res_guard &&
                      ((tile_operand(res_guard, nir_op_iand, 0) == inner_guard &&
                        tile_operand(res_guard, nir_op_iand, 1) == outer_guard) ||
                       (tile_operand(res_guard, nir_op_iand, 0) == outer_guard &&
                        tile_operand(res_guard, nir_op_iand, 1) == inner_guard));
      if (exact_outer || combined) {
         nir_foreach_use(use, &load->def) {
            nir_alu_instr *sel = nir_instr_as_alu(nir_src_use_instr(use));
            if (sel->def.num_components == 1 && sel->instr.block == load->instr.block &&
                (!combined || air_literal(tile_operand(&sel->def, nir_op_bcsel, 2), 0))) {
               address = inner_addr;
               replace = &sel->def;
               merged_mask = combined;
            }
            break;
         }
      }
   }

   nir_def *guard = tile_operand(address, nir_op_bcsel, 0);
   nir_def *offset = tile_operand(address, nir_op_bcsel, 1);
   if (guard && offset && air_literal(tile_operand(address, nir_op_bcsel, 2), 0)) {
      nir_def *base;
      uint32_t byte;
      if (!air_base_offset(offset, &base, &byte))
         return false;
      nir_def *value = replace ? replace : &load->def;
      struct air_window cand = {0};
      if (air_window_guard(guard, (unsigned)slot, base, byte, &cand) &&
          (merged_mask || air_result_masked(value, guard))) {
         cand.load = load;
         cand.base = base;
         cand.guard = guard;
         cand.replace = replace;
         cand.slot = (unsigned)slot;
         cand.byte = byte;
         cand.dom_guard = false;
         cand.remask = merged_mask;
         *out = cand;
         return true;
      }
      if (!replace) {
         nir_def *dom = air_enclosing_window(load->instr.block, (unsigned)slot, base, byte, &cand);
         if (dom && air_pure_word_guard(guard, (unsigned)slot, offset, cand.raw_size)) {
            nir_def *sel_def = NULL;
            if (air_result_guard(&load->def) == guard) {
               nir_foreach_use(use, &load->def) {
                  nir_alu_instr *sel = nir_instr_as_alu(nir_src_use_instr(use));
                  if (sel->def.num_components == 1 && sel->instr.block == load->instr.block)
                     sel_def = &sel->def;
                  break;
               }
            }
            cand.load = load;
            cand.base = base;
            cand.guard = dom;
            cand.replace = sel_def;
            cand.slot = (unsigned)slot;
            cand.byte = byte;
            cand.dom_guard = true;
            *out = cand;
            return true;
         }
      }
      return false;
   }

   if (replace)
      return false;
   nir_def *base;
   uint32_t byte;
   struct air_window cand = {0};
   if (!air_base_offset(address, &base, &byte))
      return false;
   nir_def *dom = air_enclosing_window(load->instr.block, (unsigned)slot, base, byte, &cand);
   if (!dom)
      return false;
   cand.load = load;
   cand.base = base;
   cand.guard = dom;
   cand.replace = NULL;
   cand.slot = (unsigned)slot;
   cand.byte = byte;
   cand.dom_guard = true;
   *out = cand;
   return true;
}

static bool
air_same_guard(const struct air_window *a, const struct air_window *b)
{
   if (a->dom_guard != b->dom_guard)
      return false;
   if (a->guard == b->guard)
      return true;
   return a->pure_guard && b->pure_guard &&
          a->raw_size == b->raw_size && a->strict_ult == b->strict_ult &&
          a->enough == b->enough && a->span == b->span &&
          a->limit_lo == b->limit_lo && a->limit_end == b->limit_end;
}

/* A checked halfword result is masked wherever its AIR bounds check fails.
 * The ISAM descriptor already returns zero per out-of-range component, so the
 * address select is redundant for every use that mask covers. Removing it
 * exposes adjacent offsets to the wrap-aware join below, including
 * one-sided tails and offsets that wrap to a valid element in the other read. */
static bool
air_half_zero_use(nir_def *value, nir_def *guard, unsigned depth)
{
   if (!depth)
      return false;
   bool masked = false;
   nir_foreach_use_including_if(src, value) {
      if (nir_src_is_if(src) || nir_src_use_instr(src)->type != nir_instr_type_alu)
         return false;
      nir_alu_instr *alu = nir_instr_as_alu(nir_src_use_instr(src));
      if (alu->op == nir_op_bcsel && src == &alu->src[1].src &&
          alu->src[0].src.ssa == guard && air_literal(alu->src[2].src.ssa, 0)) {
         masked = true;
         continue;
      }
      const bool convert = (alu->op == nir_op_u2u32 || alu->op == nir_op_mov ||
                            alu->op == nir_op_ishl || alu->op == nir_op_iand) &&
                           src == &alu->src[0].src;
      if (!convert || !air_half_zero_use(&alu->def, guard, depth - 1))
         return false;
      masked = true;
   }
   return masked;
}

/* Return b-a for small linear address expressions. OR is addition only on
 * bits proved clear, exactly as in air_base_offset above. */
static bool
air_half_delta(nir_def *a, nir_def *b, int64_t *delta, unsigned depth)
{
   if (a == b) {
      *delta = 0;
      return true;
   }
   if (!a || !b || !depth || a->bit_size != 32 || b->bit_size != 32)
      return false;
   for (unsigned side = 0; side < 2; ++side) {
      nir_def *expr = side ? b : a;
      for (unsigned i = 0; i < 2; ++i) {
         uint32_t c;
         if (!tile_literal(tile_operand(expr, nir_op_iadd, i), &c))
            continue;
         nir_def *rest = tile_operand(expr, nir_op_iadd, 1 - i);
         int64_t d;
         if (rest && air_half_delta(side ? a : rest, side ? rest : b, &d, depth - 1)) {
            *delta = side ? d + c : d - c;
            return true;
         }
      }
   }
   if (!nir_def_is_alu(a) || !nir_def_is_alu(b))
      return false;
   nir_alu_instr *aa = nir_def_as_alu(a), *bb = nir_def_as_alu(b);
   if (aa->op != bb->op)
      return false;
   if (aa->op == nir_op_ishl || aa->op == nir_op_imul) {
      uint32_t c;
      if (!tile_literal(aa->src[1].src.ssa, &c) || !air_literal(bb->src[1].src.ssa, c))
         return false;
      int64_t d;
      if (!air_half_delta(aa->src[0].src.ssa, bb->src[0].src.ssa, &d, depth - 1))
         return false;
      *delta = aa->op == nir_op_ishl ? d * (int64_t)(UINT64_C(1) << (c & 31)) : d * c;
      return true;
   }
   if (aa->op == nir_op_iadd) {
      for (unsigned i = 0; i < 2; ++i)
         if (aa->src[i].src.ssa == bb->src[i].src.ssa)
            return air_half_delta(aa->src[1 - i].src.ssa, bb->src[1 - i].src.ssa, delta, depth - 1);
   }
   if (aa->op == nir_op_ior) {
      for (unsigned i = 0; i < 2; ++i) {
         if (aa->src[i].src.ssa != bb->src[i].src.ssa)
            continue;
         uint32_t ca, cb;
         nir_def *other = aa->src[i].src.ssa;
         if (!tile_literal(aa->src[1 - i].src.ssa, &ca) || !tile_literal(bb->src[1 - i].src.ssa, &cb) ||
             (ca & ~air_zero_low_bits(other)) || (cb & ~air_zero_low_bits(other)))
            return false;
         *delta = (int64_t)cb - ca;
         return true;
      }
   }
   return false;
}

static nir_def *
air_half_find_guard(nir_def *value, unsigned depth)
{
   if (!depth)
      return NULL;
   nir_foreach_use_including_if(src, value) {
      if (nir_src_is_if(src) || nir_src_use_instr(src)->type != nir_instr_type_alu)
         continue;
      nir_alu_instr *alu = nir_instr_as_alu(nir_src_use_instr(src));
      if (alu->op == nir_op_bcsel && src == &alu->src[1].src)
         return alu->src[0].src.ssa;
      if ((alu->op == nir_op_u2u32 || alu->op == nir_op_mov || alu->op == nir_op_ishl || alu->op == nir_op_iand) &&
          src == &alu->src[0].src) {
         nir_def *guard = air_half_find_guard(&alu->def, depth - 1);
         if (guard)
            return guard;
      }
   }
   return NULL;
}

static nir_def *
air_half_unchecked(nir_builder *b, nir_def *address, nir_def *guard)
{
   if (tile_operand(address, nir_op_bcsel, 0) == guard &&
       air_literal(tile_operand(address, nir_op_bcsel, 2), 0))
      return tile_operand(address, nir_op_bcsel, 1);
   if (!nir_def_is_alu(address))
      return NULL;
   nir_alu_instr *alu = nir_def_as_alu(address);
   const bool identity = alu->op == nir_op_iadd && air_literal(alu->src[0].src.ssa, 0);
   const bool align = alu->op == nir_op_iand && air_literal(alu->src[1].src.ssa, ~1u);
   const bool shift = (alu->op == nir_op_ishl || alu->op == nir_op_ushr) &&
                      air_literal(alu->src[1].src.ssa, 1);
   if (!identity && !align && !shift)
      return NULL;
   nir_def *next = air_half_unchecked(b, alu->src[0].src.ssa, guard);
   if (!next)
      return NULL;
   return align ? next : nir_build_alu2(b, alu->op, next, alu->src[1].src.ssa);
}

struct air_half {
   nir_intrinsic_instr *load;
   nir_def *offset;
};

static bool
air_half_read(nir_builder *b, nir_intrinsic_instr *load, struct air_half *out)
{
   if (load->intrinsic != nir_intrinsic_load_ssbo || load->def.bit_size != 16 ||
       load->def.num_components != 1 || nir_intrinsic_offset_shift(load) ||
       nir_intrinsic_align_mul(load) < 2 || nir_intrinsic_align_offset(load) & 1)
      return false;
   const enum gl_access_qualifier access = nir_intrinsic_access(load);
   if (access == (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE)) {
      *out = (struct air_half){load, load->src[1].ssa};
      return true;
   }
   if (access != (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER))
      return false;
   nir_def *guard = air_half_find_guard(&load->def, 8);
   if (!guard || !air_half_zero_use(&load->def, guard, 8))
      return false;
   nir_def *offset = air_half_unchecked(b, load->src[1].ssa, guard);
   if (!offset)
      return false;
   nir_src_rewrite(&load->src[1], offset);
   nir_intrinsic_set_access(load, ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
   *out = (struct air_half){load, offset};
   return true;
}

static bool
air_half_between(nir_instr *first, nir_instr *last)
{
   for (nir_instr *instr = nir_instr_next(first); instr != last; instr = nir_instr_next(instr)) {
      if (instr->type != nir_instr_type_intrinsic)
         continue;
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      if (intr->intrinsic != nir_intrinsic_load_ssbo && intr->intrinsic != nir_intrinsic_load_ubo &&
          intr->intrinsic != nir_intrinsic_bindless_resource_ir3)
         return false;
   }
   return true;
}

static bool
join_adjacent_halves(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   nir_foreach_block(block, impl) {
      struct air_half halves[128];
      unsigned count = 0;
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic || count == ARRAY_SIZE(halves))
            continue;
         b.cursor = nir_before_instr(instr);
         if (air_half_read(&b, nir_instr_as_intrinsic(instr), &halves[count]))
            ++count;
      }
      for (unsigned i = 0; i < count; ++i) {
         for (unsigned j = i + 1; j < count; ++j) {
            struct air_half *lo = &halves[i], *hi = &halves[j];
            int64_t delta;
            if (lo->load->src[0].ssa != hi->load->src[0].ssa ||
                !air_half_delta(lo->offset, hi->offset, &delta, 12) || delta != 2 ||
                !air_half_between(&lo->load->instr, &hi->load->instr))
               continue;
            b.cursor = nir_before_instr(&lo->load->instr);
            /* With two-byte alignment, only fffffffe + 2 wraps. Read the
             * wrapped high half as component zero instead of joining the
             * two addresses into an out-of-range vector. */
            nir_def *wrap = nir_ieq_imm(&b, lo->offset, UINT32_MAX - 1);
            nir_def *offset = nir_bcsel(&b, wrap, nir_imm_int(&b, 0), lo->offset);
            nir_def *vec = nir_load_ssbo(&b, 2, 16, lo->load->src[0].ssa, offset,
                                         .align_mul = 2,
                                         .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
            nir_def_rewrite_uses(&lo->load->def, nir_channel(&b, vec, 0));
            nir_def *high = nir_bcsel(&b, wrap, nir_channel(&b, vec, 0), nir_channel(&b, vec, 1));
            nir_def_rewrite_uses(&hi->load->def, high);
            nir_instr_remove(&hi->load->instr);
            nir_instr_remove(&lo->load->instr);
            nir_validate_shader(nir, "adjacent halves");
            return nir_progress(true, impl, nir_metadata_control_flow);
         }
      }
   }
   return false;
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
      struct air_window runtime[64];
      unsigned count = 0, rcount = 0;
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (count < ARRAY_SIZE(words) && air_constant_word(intr, cached, &words[count])) {
            ++count;
         } else if (rcount < ARRAY_SIZE(runtime) &&
                    air_window_word(intr, cached, &runtime[rcount])) {
            ++rcount;
         }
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

         /* Join guarded runtime-base runs starting from the lowest unconsumed
          * word of each contiguous group so scrambled order stays aligned. */
         bool merged = true;
         while (merged) {
            merged = false;
            for (unsigned i = 0; i < rcount; ++i) {
               if (!runtime[i].load)
                  continue;
               uint64_t start = runtime[i].byte;
               if (start < runtime[i].limit_lo || start + 4ull * width > runtime[i].limit_end)
                  continue;
               bool has_prev = false;
               for (unsigned j = 0; j < rcount; ++j) {
                  if (runtime[j].load && runtime[j].slot == runtime[i].slot &&
                      runtime[j].base == runtime[i].base &&
                      (uint64_t)runtime[j].byte + 4ull == start &&
                      runtime[j].limit_lo == runtime[i].limit_lo &&
                      runtime[j].limit_end == runtime[i].limit_end &&
                      air_same_guard(&runtime[i], &runtime[j])) {
                     has_prev = true;
                     break;
                  }
               }
               if (has_prev)
                  continue;
               struct air_window *run[4] = {&runtime[i]};
               unsigned n = 1, first = i;
               for (; n < width; ++n) {
                  for (unsigned j = 0; j < rcount; ++j) {
                     if (runtime[j].load && runtime[j].slot == runtime[i].slot &&
                         runtime[j].base == runtime[i].base &&
                         (uint64_t)runtime[j].byte == start + 4ull * n &&
                         air_same_guard(&runtime[i], &runtime[j])) {
                        first = MIN2(first, j);
                        run[n] = &runtime[j];
                        break;
                     }
                  }
                  if (!run[n])
                     break;
               }
               if (n < width)
                  continue;
               unsigned slot = runtime[i].slot;
               prefix[slot] = MAX2(prefix[slot], n);
               b.cursor = nir_before_instr(&runtime[first].load->instr);
               nir_def *off = runtime[i].byte ? nir_iadd_imm(&b, runtime[i].base, runtime[i].byte)
                                              : runtime[i].base;
               nir_def *addr = runtime[i].dom_guard
                                  ? off
                                  : nir_bcsel(&b, runtime[first].guard, off, nir_imm_int(&b, 0));
               nir_def *vec = nir_load_ssbo(&b, n, 32, runtime[first].load->src[0].ssa, addr,
                                            .align_mul = 4,
                                            .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
               for (unsigned k = 0; k < n; ++k) {
                  nir_def *ch = nir_channel(&b, vec, k);
                  if (run[k]->remask)
                     ch = nir_bcsel(&b, runtime[first].guard, ch, nir_imm_int(&b, 0));
                  nir_def *value = run[k]->replace ? run[k]->replace : &run[k]->load->def;
                  nir_def_rewrite_uses(value, ch);
                  run[k]->load = NULL;
               }
               progress = true;
               merged = true;
               break;
            }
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
