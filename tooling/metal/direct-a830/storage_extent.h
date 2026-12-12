/* SPDX-License-Identifier: MIT */
#pragma once

#include "compiler.h"
#include "air_reads.h"
#include "rt/ray_query.h"
#include "nir_builder.h"
#include "util/u_dynarray.h"

/* Keep operations separate. In particular, overflow in an intermediate
 * addition must invalidate the proof even if the result is shifted down
 * or multiplied by zero. Intern common terms across vector components. */
static uint8_t
interval_term(struct piano_direct_intervals *p, enum piano_interval_op op,
              unsigned a, unsigned b, unsigned aux, uint32_t value)
{
   if (a == UINT8_MAX || b == UINT8_MAX)
      return UINT8_MAX;
   if (op == PIANO_UNION && a == b)
      return a;
   if (op == PIANO_ADD) {
      if (p->terms[a - 1].op == PIANO_CONSTANT && !p->terms[a - 1].value)
         return b;
      if (p->terms[b - 1].op == PIANO_CONSTANT && !p->terms[b - 1].value)
         return a;
   }
   struct piano_interval_term t = {value, op, a, b, aux};
   for (unsigned i = 0; i < p->count; ++i)
      if (!memcmp(&p->terms[i], &t, sizeof(t)))
         return i + 1;
   if (p->count == PIANO_INTERVAL_TERMS)
      return UINT8_MAX;
   p->terms[p->count++] = t;
   return p->count;
}

/* Recognize the AIR masked word read only when the guard checks the
 * exact constant byte and descriptor. The evaluator requires a full
 * inline view containing this word. With that precondition the guard is
 * true, including the dword truncation. All other selects union both
 * arms, including a potentially executed load from the first word. */
static uint8_t
inline_checked_word(struct piano_direct_intervals *p, nir_scalar sel)
{
   nir_scalar yes = nir_scalar_chase_alu_src(sel, 1);
   if (!nir_scalar_is_intrinsic(yes) || nir_scalar_intrinsic_op(yes) != nir_intrinsic_load_ssbo)
      return UINT8_MAX;
   nir_intrinsic_instr *load = nir_def_as_intrinsic(yes.def);
   uint32_t slot, byte;
   if (load->def.bit_size != 32 || load->def.num_components > 4 ||
       nir_intrinsic_offset_shift(load) != 2 || nir_intrinsic_access(load) ||
       !air_record(load, &slot) || slot >= PIANO_DIRECT_BINDINGS)
      return UINT8_MAX;
   nir_scalar test = nir_scalar_chase_alu_src(sel, 0);
   nir_def *guard = test.def;
   nir_def *fits = tile_operand(guard, nir_op_iand, 1);
   if (guard->num_components != 1 || !tile_literal(tile_operand(fits, nir_op_uge, 1), &byte) ||
       byte % 4 || byte > INT32_MAX ||
       !air_read_guard(air_word_index(load->src[1].ssa), guard, slot, 4 * load->def.num_components))
      return UINT8_MAX;
   uint8_t off = interval_term(p, PIANO_CONSTANT, 0, 0, 0, byte);
   return interval_term(p, PIANO_INLINE_WORD, off, 0, slot, (load->def.num_components << 8) | yes.comp);
}

/* Canonicalize boolean mask updates on the analysis copy. */
static bool
storage_mask(nir_builder *b, nir_alu_instr *alu, void *unused)
{
   if (alu->op != nir_op_bcsel || alu->def.bit_size != 1 || alu->def.num_components != 1)
      return false;
   nir_def *cond = tile_operand(&alu->def, nir_op_bcsel, 0);
   nir_def *yes = tile_operand(&alu->def, nir_op_bcsel, 1);
   nir_def *no = tile_operand(&alu->def, nir_op_bcsel, 2);
   if (!cond || !yes || !no || !nir_def_is_const(yes) || !nir_scalar_as_bool(nir_get_scalar(yes, 0)))
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def_replace(&alu->def, nir_def_is_const(no) && !nir_scalar_as_bool(nir_get_scalar(no, 0)) ?
                             cond : nir_ior(b, cond, no));
   return true;
}

/* A zero-based unit recurrence with an unsigned bottom test. Reject
 * alternative header predecessors. Earlier exits only shrink the set. */
static uint32_t
storage_trip_count(nir_def *def)
{
   nir_def *init, *next;
   nir_loop *loop = tile_recurrence(def, &init, &next);
   if (!loop || !air_literal(init, 0))
      return 0;
   nir_def *add = next;
   uint32_t mask = UINT32_MAX;
   if (tile_operand(next, nir_op_iand, 0)) {
      if (!tile_literal(tile_operand(next, nir_op_iand, 1), &mask) || (mask & (mask + 1)))
         return 0;
      add = tile_operand(next, nir_op_iand, 0);
   }
   if (tile_operand(add, nir_op_iadd, 0) != def || !air_literal(tile_operand(add, nir_op_iadd, 1), 1))
      return 0;
   nir_cf_node *prev = nir_cf_node_prev(&nir_loop_last_block(loop)->cf_node);
   if (!prev || prev->type != nir_cf_node_if)
      return 0;
   nir_if *branch = nir_cf_node_as_if(prev);
   nir_def *test = branch->condition.ssa;
   uint32_t limit;
   if (nir_block_ends_in_break(nir_if_first_then_block(branch)) &&
       tile_operand(test, nir_op_ieq, 0) == next &&
       tile_literal(tile_operand(test, nir_op_ieq, 1), &limit) && limit <= mask && limit <= INT32_MAX)
      return limit;
   if (!nir_block_ends_in_break(nir_if_first_else_block(branch)) ||
       tile_operand(test, nir_op_ult, 0) != next ||
       !tile_literal(tile_operand(test, nir_op_ult, 1), &limit) || limit > INT32_MAX || limit > mask)
      return 0;
   return limit;
}

/* Match the tested SSA channel itself. In particular, signed upper
 * bounds alone do not rule out negative coordinates. An OR lane
 * bypassed by a constant true mask carries no bound. */
static nir_scalar
storage_coordinate(nir_def *guard, nir_scalar coord)
{
   nir_scalar none = {0};
   if (!guard || coord.def->bit_size != 32 || !nir_def_is_alu(guard))
      return none;
   nir_def *test = tile_operand(guard, nir_op_bcsel, 0);
   if (test) {
      nir_def *yes = tile_operand(guard, nir_op_bcsel, 1);
      nir_def *no = tile_operand(guard, nir_op_bcsel, 2);
      if (!yes || !no || !nir_def_is_const(yes) || !nir_def_is_const(no) ||
          nir_scalar_as_bool(nir_get_scalar(yes, 0)) || !nir_scalar_as_bool(nir_get_scalar(no, 0)) ||
          !nir_def_is_alu(test) || nir_def_as_alu(test)->op != nir_op_bany_inequal4)
         return none;
   } else if (nir_def_as_alu(guard)->op == nir_op_ult) {
      nir_scalar cmp = nir_get_scalar(guard, 0);
      return nir_scalar_equal(nir_scalar_chase_movs(nir_scalar_chase_alu_src(cmp, 0)), coord) ?
             nir_scalar_chase_alu_src(cmp, 1) : none;
   } else if (nir_def_as_alu(guard)->op != nir_op_ball_iequal4) {
      return none;
   }

   nir_alu_instr *eq = nir_def_as_alu(test ? test : guard);
   if (eq->src[0].src.ssa->bit_size != 1)
      return none;
   for (unsigned c = 0; c < 4; ++c) {
      nir_scalar lane = nir_scalar_resolved(eq->src[0].src.ssa, eq->src[0].swizzle[c]);
      nir_scalar want = nir_scalar_resolved(eq->src[1].src.ssa, eq->src[1].swizzle[c]);
      if (!nir_scalar_is_const(want) || nir_scalar_as_bool(want) != !test ||
          !nir_scalar_is_alu(lane) || nir_scalar_alu_op(lane) != nir_op_ior)
         continue;
      nir_scalar upper = nir_scalar_chase_alu_src(lane, 0);
      nir_scalar other = nir_scalar_chase_movs(nir_scalar_chase_alu_src(lane, 1));
      if (!nir_scalar_is_alu(upper) || nir_scalar_alu_op(upper) != (test ? nir_op_ige : nir_op_ult) ||
          !nir_scalar_equal(nir_scalar_chase_movs(nir_scalar_chase_alu_src(upper, 0)), coord))
         continue;
      if (test) {
         if (!nir_scalar_is_alu(other) || nir_scalar_alu_op(other) != nir_op_ilt ||
             !nir_scalar_equal(nir_scalar_chase_movs(nir_scalar_chase_alu_src(other, 0)), coord))
            continue;
         nir_scalar zero = nir_scalar_chase_alu_src(other, 1);
         if (!nir_scalar_is_const(zero) || nir_scalar_as_uint(zero))
            continue;
      } else if (!nir_scalar_is_const(other) || nir_scalar_as_bool(other)) {
         continue;
      }
      return nir_scalar_chase_alu_src(upper, 1);
   }
   return none;
}

static uint8_t
storage_offset(struct piano_direct_intervals *p, nir_scalar s, const uint16_t local[3],
               unsigned *budget, nir_def *guard)
{
   if (!*budget)
      return UINT8_MAX;
   --*budget;
   s = nir_scalar_chase_movs(s);
   if (s.def->bit_size != 32 && s.def->bit_size != 64)
      return UINT8_MAX;
   if (nir_scalar_is_const(s)) {
      uint64_t value = nir_scalar_as_uint(s);
      return value > INT32_MAX ? UINT8_MAX : interval_term(p, PIANO_CONSTANT, 0, 0, 0, value);
   }
   nir_scalar limit = storage_coordinate(guard, s);
   if (limit.def) {
      unsigned mark = p->count;
      uint8_t bound = storage_offset(p, limit, local, budget, NULL);
      if (bound != UINT8_MAX) {
         uint8_t below = interval_term(p, PIANO_BELOW, bound, 0, 0, 0);
         unsigned keep = p->count;
         uint8_t grid = storage_offset(p, s, local, budget, NULL);
         if (grid != UINT8_MAX)
            return interval_term(p, PIANO_INTERSECT, grid, below, 0, 0);
         p->count = keep;
         return below;
      }
      p->count = mark;
   }
   if (nir_scalar_is_intrinsic(s)) {
      if (s.def->bit_size != 32)
         return UINT8_MAX;
      nir_intrinsic_instr *intr = nir_def_as_intrinsic(s.def);
      uint32_t byte, slot;
      switch (intr->intrinsic) {
      case nir_intrinsic_load_ubo:
         if (!air_literal(intr->src[0].ssa, PIANO_DIRECT_AIR_UBO) ||
             !tile_literal(intr->src[1].ssa, &byte) || byte % 4 ||
             byte / 4 + s.comp >= PIANO_DIRECT_AIR_BLOB_DWORD)
            return UINT8_MAX;
         return interval_term(p, PIANO_PUSH_WORD, 0, 0, 0, byte / 4 + s.comp);
      case nir_intrinsic_load_ssbo: {
         if (!air_record(intr, &slot) || slot >= PIANO_DIRECT_BINDINGS ||
             (nir_intrinsic_access(intr) & (ACCESS_COHERENT | ACCESS_VOLATILE)) ||
             nir_intrinsic_offset_shift(intr) >= 32)
            return UINT8_MAX;
         /* The descriptor is just a source identifier. The engine has to
          * prove that it still contains encoder-owned inline bytes. */
         uint8_t off = storage_offset(p, nir_get_scalar(intr->src[1].ssa, 0), local, budget, guard);
         return interval_term(p, PIANO_INLINE_WORD, off, 0, slot,
                              (nir_intrinsic_offset_shift(intr) << 16) |
                              (intr->def.num_components << 8) | s.comp);
      }
      case nir_intrinsic_load_base_workgroup_id:
      case nir_intrinsic_load_base_global_invocation_id:
         return interval_term(p, PIANO_CONSTANT, 0, 0, 0, 0);
      case nir_intrinsic_load_workgroup_id:
         return interval_term(p, PIANO_GROUP_ID, 0, 0, s.comp, 1);
      case nir_intrinsic_load_num_workgroups:
         return interval_term(p, PIANO_GROUP_COUNT, 0, 0, s.comp, 0);
      case nir_intrinsic_load_global_invocation_id:
         return interval_term(p, PIANO_GROUP_ID, 0, 0, s.comp, local[s.comp]);
      case nir_intrinsic_load_local_invocation_id:
         return interval_term(p, PIANO_LOCAL_ID, 0, 0, 0, local[s.comp]);
      case nir_intrinsic_load_local_invocation_index:
         return interval_term(p, PIANO_LOCAL_ID, 0, 0, 0, (uint32_t)local[0] * local[1] * local[2]);
      default:
         return UINT8_MAX;
      }
   }
   if (nir_def_instr_type(s.def) == nir_instr_type_phi && s.def->num_components == 1) {
      if (s.def->bit_size != 32)
         return UINT8_MAX;
      nir_cf_node *prev = nir_cf_node_prev(&nir_def_block(s.def)->cf_node);
      if (guard && prev && prev->type == nir_cf_node_if) {
         nir_if *branch = nir_cf_node_as_if(prev);
         if (branch->condition.ssa == guard && nir_block_num_preds(nir_def_block(s.def)) == 2 &&
             nir_if_first_then_block(branch) == nir_if_last_then_block(branch)) {
            nir_phi_src *src = nir_phi_get_src_from_block(nir_def_as_phi(s.def), nir_if_last_then_block(branch));
            return storage_offset(p, nir_get_scalar(src->src.ssa, 0), local, budget, guard);
         }
      }
      uint32_t limit = storage_trip_count(s.def);
      if (!limit && guard) {
         nir_foreach_phi(phi, nir_def_block(s.def)) {
            if (phi->def.bit_size != 1 || phi->def.num_components != 1)
               continue;
            uint32_t high = active_tile_max(s.def, &phi->def);
            if (high < INT32_MAX && storage_active(guard, &phi->def)) {
               limit = high + 1;
               break;
            }
         }
      }
      return limit ? interval_term(p, PIANO_LOCAL_ID, 0, 0, 0, limit) : UINT8_MAX;
   }
   if (!nir_scalar_is_alu(s))
      return UINT8_MAX;
   nir_op op = nir_scalar_alu_op(s);
   enum piano_interval_op code;
   switch (op) {
   case nir_op_i2i64: case nir_op_u2u64: case nir_op_u2u32: {
      nir_scalar src = nir_scalar_chase_alu_src(s, 0);
      return storage_offset(p, src, local, budget, guard);
   }
   case nir_op_umin: code = PIANO_MIN; break;
   case nir_op_iand: code = PIANO_MASK; break;
   case nir_op_ior: code = PIANO_OR; break;
   case nir_op_iadd: {
      /* Uniform extent minus tile origin. Only accept the subtraction
       * when every point in the input intervals is non-wrapping. */
      nir_scalar y = nir_scalar_chase_alu_src(s, 1);
      if (nir_scalar_is_alu(y) && nir_scalar_alu_op(y) == nir_op_ineg) {
         uint8_t left = storage_offset(p, nir_scalar_chase_alu_src(s, 0), local, budget, guard);
         uint8_t right = storage_offset(p, nir_scalar_chase_alu_src(y, 0), local, budget, guard);
         return interval_term(p, PIANO_SUB, left, right, 0, 0);
      }
      code = PIANO_ADD;
      break;
   }
   case nir_op_imul: code = PIANO_MUL; break;
   case nir_op_ishl: code = PIANO_SHL; break;
   case nir_op_ushr: code = PIANO_SHR; break;
   case nir_op_umax: code = PIANO_MAX; break;
   case nir_op_bcsel: {
      nir_scalar c = nir_scalar_chase_alu_src(s, 0);
      if (nir_scalar_is_const(c))
         return storage_offset(p, nir_scalar_chase_alu_src(s, nir_scalar_as_bool(c) ? 1 : 2), local, budget, guard);
      if (c.def->num_components == 1 && storage_active(guard, c.def))
         return storage_offset(p, nir_scalar_chase_alu_src(s, 1), local, budget, guard);
      uint8_t word = inline_checked_word(p, s);
      if (word != UINT8_MAX)
         return word;
      code = PIANO_UNION;
      break;
   }
   default: return UINT8_MAX;
   }
   unsigned arm = op == nir_op_bcsel;
   uint8_t x = storage_offset(p, nir_scalar_chase_alu_src(s, arm), local, budget, guard);
   uint8_t y = storage_offset(p, nir_scalar_chase_alu_src(s, arm + 1), local, budget, guard);
   return interval_term(p, code, x, y, 0, 0);
}

static void
storage_guarded_access(struct piano_direct_intervals *p, unsigned slot, nir_scalar offset,
               unsigned shift, unsigned width, const uint16_t local[3],
               bool aligned_root, unsigned displacement, unsigned checked_span, nir_block *block)
{
   uint8_t *root = &p->root[slot];
   if (*root == UINT8_MAX)
      return;
   nir_def *guard = NULL;
   if (block && block->cf_node.parent->type == nir_cf_node_if) {
      nir_if *branch = nir_cf_node_as_if(block->cf_node.parent);
      if (block == nir_if_first_then_block(branch))
         guard = branch->condition.ssa;
   }
   unsigned budget = 256, mark = p->count;
   uint8_t ref = storage_offset(p, offset, local, &budget, guard);
   if (shift >= 32 || displacement > UINT8_MAX)
      ref = UINT8_MAX;
   if (checked_span)
      ref = interval_term(p, PIANO_CHECKED_WORD, ref, 0, slot, checked_span | (displacement << 16));
   else
      ref = interval_term(p, PIANO_ACCESS, ref, 0, shift | (aligned_root ? 128 : 0),
                          width | (displacement << 16));
   if (*root && *root != ref)
      ref = interval_term(p, PIANO_UNION, *root, ref, 0, 0);
   if (ref == UINT8_MAX)
      p->count = mark;
   *root = ref;
}

/* Static AIR root loads have already become driver UBO reads. Match a
 * whole, unswizzled 64-bit field of exactly this table. */
static bool
extent_root_field(nir_def *def, uint32_t *byte)
{
   if (!def || !nir_def_is_alu(def) || def->num_components != 1 || def->bit_size != 64)
      return false;
   nir_alu_instr *pack = nir_def_as_alu(def);
   if (pack->op != nir_op_pack_64_2x32 || pack->src[0].swizzle[0] != 0 ||
       pack->src[0].swizzle[1] != 1)
      return false;
   nir_def *words = pack->src[0].src.ssa;
   if (!nir_def_is_intrinsic(words) || words->num_components != 2 || words->bit_size != 32)
      return false;
   nir_intrinsic_instr *load = nir_def_as_intrinsic(words);
   return load->intrinsic == nir_intrinsic_load_ubo &&
          air_literal(load->src[0].ssa, PIANO_DIRECT_AIR_ROOT_UBO) &&
          tile_literal(load->src[1].ssa, byte);
}

/* Prove length >= width && length - width >= off using the length of
 * this exact static root. The pointer matcher separately proves that
 * the false arm selects the sink and the actual dword is inside width. */
static unsigned
extent_checked_span(nir_def *select, nir_def *off, uint32_t base, unsigned displacement)
{
   nir_def *guard = tile_operand(select, nir_op_bcsel, 0);
   nir_def *enough = tile_operand(guard, nir_op_iand, 0);
   nir_def *fits = tile_operand(guard, nir_op_iand, 1);
   nir_def *length = tile_operand(enough, nir_op_uge, 0);
   nir_def *width = tile_operand(enough, nir_op_uge, 1);
   nir_def *last = tile_operand(fits, nir_op_uge, 0);
   nir_def *neg = tile_operand(last, nir_op_iadd, 1);
   uint32_t byte;
   if (!extent_root_field(length, &byte) || byte != base + 16 ||
       tile_operand(fits, nir_op_uge, 1) != off || tile_operand(last, nir_op_iadd, 0) != length ||
       !width || !nir_def_is_const(width) || !neg || !nir_def_is_const(neg))
      return 0;
   uint64_t n = nir_scalar_as_uint(nir_get_scalar(width, 0));
   if (n > UINT16_MAX || n < displacement + 4 || nir_scalar_as_uint(nir_get_scalar(neg, 0)) != 0 - n)
      return 0;
   return n;
}

/* Checked scalar AIR accesses, including successive words of a vector:
 * (ok ? root.base + (off & ~3) : sink) + 4 * (((ok ? off & 3 : 0) >> 2) + k).
 * The shifted remainder is always zero. Match the exact kind field,
 * which pack_roots sets to zero for ordinary (non-RT) slots. */
static bool
extent_root_access(nir_intrinsic_instr *intr, bool store, bool with_offset,
                   unsigned *slot, nir_scalar *offset, unsigned *displacement, unsigned *checked_span)
{
   nir_def *value = store ? intr->src[0].ssa : &intr->def;
   if (value->bit_size != 32 || value->num_components != 1 ||
       (with_offset && (nir_intrinsic_base(intr) || !air_literal(intr->src[store + 1].ssa, 0))))
      return false;
   nir_def *addr = intr->src[store].ssa;
   nir_def *select = tile_operand(addr, nir_op_iadd, 0);
   nir_def *ptr = tile_operand(select, nir_op_bcsel, 1);
   nir_def *aligned = tile_operand(ptr, nir_op_iadd, 1);
   nir_def *off = tile_operand(aligned, nir_op_iadd, 0);
   nir_def *neg = tile_operand(aligned, nir_op_iadd, 1);
   nir_def *rem = tile_operand(neg, nir_op_ineg, 0);
   nir_def *low = tile_operand(rem, nir_op_pack_64_2x32_split, 0);
   nir_def *word = tile_operand(low, nir_op_iand, 0);
   uint32_t base, kind, sink;
   if (!off || !extent_root_field(tile_operand(ptr, nir_op_iadd, 0), &base) ||
       base % PIANO_ROOT_ENTRY_BYTES || base / PIANO_ROOT_ENTRY_BYTES < PIANO_ROOT_FIRST_SLOT ||
       !extent_root_field(tile_operand(select, nir_op_bcsel, 2), &sink) || sink != PIANO_ROOT_ENTRY_BYTES ||
       !extent_root_field(tile_operand(off, nir_op_iadd, 0), &kind) || kind != base + 24 ||
       tile_operand(word, nir_op_unpack_64_2x32_split_x, 0) != off ||
       !air_literal(tile_operand(low, nir_op_iand, 1), 3) ||
       !air_literal(tile_operand(rem, nir_op_pack_64_2x32_split, 1), 0))
      return false;
   nir_def *delta = tile_operand(addr, nir_op_iadd, 1);
   nir_def *shift = tile_operand(tile_operand(delta, nir_op_ishl, 0), nir_op_u2u64, 0);
   uint32_t word_index = 0;
   if (tile_operand(shift, nir_op_iadd, 0)) {
      if (!tile_literal(tile_operand(shift, nir_op_iadd, 1), &word_index) || word_index >= 16)
         return false;
      shift = tile_operand(shift, nir_op_iadd, 0);
   }
   nir_def *part = tile_operand(shift, nir_op_ushr, 0);
   if (!air_literal(tile_operand(delta, nir_op_ishl, 1), 2) ||
       !air_literal(tile_operand(shift, nir_op_ushr, 1), 2) ||
       !air_literal(tile_operand(part, nir_op_bcsel, 2), 0) ||
       tile_operand(tile_operand(part, nir_op_bcsel, 1), nir_op_u2u32, 0) != low)
      return false;
   *slot = base / PIANO_ROOT_ENTRY_BYTES - PIANO_ROOT_FIRST_SLOT;
   *displacement = word_index * 4;
   *checked_span = store ? extent_checked_span(select, off, base, *displacement) : 0;
   nir_def *wide = tile_operand(off, nir_op_iadd, 1);
   if (*slot >= PIANO_DIRECT_BINDINGS || !wide || !nir_def_is_alu(wide) ||
       nir_def_as_alu(wide)->op != nir_op_u2u64)
      return false;
   *offset = nir_scalar_chase_alu_src(nir_get_scalar(wide, 0), 0);
   return offset->def->bit_size == 32;
}

static uint32_t
bounded_root_accesses(nir_shader *nir, struct piano_direct_intervals *p, uint32_t writes,
                      uint32_t *opaque)
{
   uint32_t seen = 0;
   nir_foreach_block(block, nir_shader_get_entrypoint(nir)) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         switch (intr->intrinsic) {
         case nir_intrinsic_load_global:
         case nir_intrinsic_store_global:
         case nir_intrinsic_load_global_offset:
         case nir_intrinsic_store_global_offset: {
            unsigned slot, displacement, checked_span;
            nir_scalar offset;
            bool store = intr->intrinsic == nir_intrinsic_store_global_offset ||
                         intr->intrinsic == nir_intrinsic_store_global;
            bool with_offset = intr->intrinsic == nir_intrinsic_store_global_offset ||
                               intr->intrinsic == nir_intrinsic_load_global_offset;
            if (!extent_root_access(intr, store, with_offset, &slot, &offset, &displacement, &checked_span) ||
                (store && !(writes & (1u << slot)))) {
               /* Do not keep a partial proof when another pointer might
                * refer to this or any other slot, including SSBO aliases. */
               *opaque = UINT32_MAX;
               return 0;
            }
            storage_guarded_access(p, slot, offset, 0, 4, nir->info.workgroup_size, true,
                                   displacement, checked_span, block);
            seen |= 1u << slot;
            break;
         }
         case nir_intrinsic_load_global_constant:
         case nir_intrinsic_load_global_constant_offset:
         case nir_intrinsic_global_atomic:
         case nir_intrinsic_global_atomic_swap:
            *opaque = UINT32_MAX;
            return 0;
         default:
            break;
         }
      }
   }
   return seen;
}

/* Repeated checked reads of a parameter table address either word
 * zero or a static offset. Their hull is exactly one prefix, so emit
 * it only once per binding. Keep unmasked nonzero starts separate. */
static unsigned
storage_prefix(nir_def *index, unsigned shift, unsigned width)
{
   if (shift >= 32 || index->bit_size != 32 || index->num_components != 1)
      return 0;
   uint32_t k = 0;
   if (!air_literal(index, 0) &&
       (!tile_literal(tile_operand(index, nir_op_bcsel, 1), &k) ||
        !air_literal(tile_operand(index, nir_op_bcsel, 2), 0)))
      return 0;
   uint64_t end = ((uint64_t)k << shift) + width;
   return end <= UINT16_MAX ? end : 0;
}

/* Run on the complete, combined SSBO operations before lowering any
 * load to ISAM or to global pointers. Promote private copies on a clone
 * so the proof cannot change scheduling, vectorization or codegen. */
static void
storage_intervals(nir_shader *shader, struct piano_direct_intervals *p, uint32_t *opaque,
                  bool air, bool roots, uint32_t writes)
{
   nir_shader *nir = shader;
   if (air) {
      nir = nir_shader_clone(NULL, shader);
      nir_lower_vars_to_ssa(nir);
      nir_lower_phis_to_scalar(nir, NULL, NULL);
      nir_opt_copy_prop(nir);
      nir_opt_remove_phis(nir);
      nir_opt_copy_prop(nir);
      nir_opt_constant_folding(nir);
      const nir_opt_peephole_select_options opts = { .limit = 48, .expensive_alu_ok = true };
      nir_opt_peephole_select(nir, &opts);
      nir_opt_copy_prop(nir);
      nir_shader_alu_pass(nir, storage_mask, nir_metadata_control_flow, NULL);
      nir_shader_alu_pass(nir, rejoin_tile_mask, nir_metadata_control_flow, NULL);
   }
   nir_metadata_require(nir_shader_get_entrypoint(nir), nir_metadata_dominance);
   if (roots) {
      uint32_t seen = bounded_root_accesses(nir, p, writes, opaque);
      *opaque &= ~seen;
   }
   /* Finish one binding at a time. Interleaved parameter loads must
    * not exhaust the shared term pool halfway through a vector of taps. */
   struct util_dynarray accesses[PIANO_DIRECT_BINDINGS];
   for (unsigned i = 0; i < ARRAY_SIZE(accesses); ++i)
      util_dynarray_init(&accesses[i], NULL);
   nir_foreach_block(block, nir_shader_get_entrypoint(nir)) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         bool store = intr->intrinsic == nir_intrinsic_store_ssbo;
         if (!store && intr->intrinsic != nir_intrinsic_load_ssbo)
            continue;
         nir_scalar index = nir_scalar_resolved(intr->src[store].ssa, 0);
         if (!nir_scalar_is_const(index)) {
            *opaque = UINT32_MAX;
            continue;
         }
         uint64_t slot = nir_scalar_as_uint(index);
         if (slot >= PIANO_DIRECT_BINDINGS)
            continue;
         util_dynarray_append(&accesses[slot], intr);
      }
   }
   for (unsigned slot = 0; slot < ARRAY_SIZE(accesses); ++slot) {
      unsigned mark = p->count, prefix = 0;
      util_dynarray_foreach(&accesses[slot], nir_intrinsic_instr *, it) {
         nir_intrinsic_instr *intr = *it;
         bool store = intr->intrinsic == nir_intrinsic_store_ssbo;
         nir_def *value = store ? intr->src[0].ssa : &intr->def;
         unsigned width = value->num_components * MAX2(value->bit_size, 8) / 8;
         nir_def *index = intr->src[store + 1].ssa;
         unsigned shift = nir_intrinsic_offset_shift(intr);
         unsigned end = storage_prefix(index, shift, width);
         if (end)
            prefix = MAX2(prefix, end);
         else
            storage_guarded_access(p, slot, nir_get_scalar(index, 0), shift, width,
                                   nir->info.workgroup_size, false, 0, 0, intr->instr.block);
      }
      if (prefix && p->root[slot] != UINT8_MAX) {
         uint8_t zero = interval_term(p, PIANO_CONSTANT, 0, 0, 0, 0);
         uint8_t ref = interval_term(p, PIANO_ACCESS, zero, 0, 0, prefix);
         p->root[slot] = p->root[slot] ? interval_term(p, PIANO_UNION, p->root[slot], ref, 0, 0) : ref;
      }
      if (p->root[slot] == UINT8_MAX)
         p->count = mark;
      util_dynarray_fini(&accesses[slot]);
   }
   if (nir != shader)
      ralloc_free(nir);
}
