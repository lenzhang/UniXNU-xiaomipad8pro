/* SPDX-License-Identifier: MIT */
#include "tile_exchanges.h"
#include "tile_outputs.h"
#include "tile_liveness.h"
#include "tile_records.h"
#include "tile_payload.h"
#include "grid_partition.h"
#include "storage_extent.h"
#include "private_windows.h"
#include "tile_votes.h"
#include "tile_remainder.h"
#include "tile_exports.h"
#include "tile_induction.h"
#include "air_reads.h"
#include "air_adjacent.h"
#include "air_packed.h"
#include "air_vectors.h"
#include "dense_copy.h"
#include "ushort.h"
#include "native_half.h"
#include "tile_halves.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%d: %s\n", __LINE__, #test); abort(); } } while (0)

static nir_builder
fixture(void)
{
   static const nir_shader_compiler_options options = {0};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "tile");
   b.shader->info.workgroup_size_variable = false;
   b.shader->info.workgroup_size[0] = 8;
   b.shader->info.workgroup_size[1] = 8;
   b.shader->info.workgroup_size[2] = 1;
   b.shader->info.shared_size = 32768;
   return b;
}

static nir_phi_instr *
counter(nir_builder *b, nir_loop *loop, nir_def *init)
{
   nir_phi_instr *phi = nir_phi_instr_create(b->shader);
   nir_def_init(&phi->instr, &phi->def, 1, init->bit_size);
   nir_phi_instr_add_src(phi, nir_loop_predecessor_block(loop), init);
   return phi;
}

static void
backedge(nir_builder *b, nir_loop *loop, nir_phi_instr *phi, nir_def *next)
{
   nir_phi_instr_add_src(phi, nir_loop_last_block(loop), next);
   b->cursor = nir_before_block(nir_loop_first_block(loop));
   nir_builder_instr_insert(b, &phi->instr);
}

static void
barrier(nir_builder *b, nir_variable_mode modes)
{
   nir_barrier(b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP,
               .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = modes);
}

enum fill { DISJOINT, OVERLAP, MISSING_Y, CARRY, OUTSIDE, READ, DEVICE, NO_JOIN, WIDE, WRAP };

static void
check_fill(enum fill kind)
{
   nir_builder b = fixture();
   if (kind == WIDE)
      b.shader->info.workgroup_size[0] = 16;
   nir_def *lane = nir_load_local_invocation_id(&b);
   nir_def *x = nir_channel(&b, lane, 0), *y = nir_channel(&b, lane, 1);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_loop *loop = nir_push_loop(&b);
   nir_phi_instr *i = counter(&b, loop, zero);
   nir_def *row = nir_ishl_imm(&b, y, 9);
   nir_def *col = nir_iadd(&b, x, nir_ishl_imm(&b, &i->def, kind == CARRY ? 2 : 3));
   nir_def *byte = nir_ishl_imm(&b, kind == MISSING_Y ? col : nir_iadd(&b, row, col), 2);
   nir_store_shared(&b, x, byte, .align_mul = 4);
   barrier(&b, kind == DEVICE ? nir_var_mem_shared | nir_var_mem_ssbo : nir_var_mem_shared);
   if (kind == READ)
      nir_load_shared(&b, 1, 32, zero, .align_mul = 4);
   nir_def *other = nir_iadd_imm(&b, byte, kind == OVERLAP ? 0 : kind == OUTSIDE ? 32768 : 16384);
   nir_store_shared(&b, y, other, .align_mul = 4);
   barrier(&b, nir_var_mem_shared);
   nir_def *next = nir_iadd_imm(&b, &i->def, 1);
   if (kind == WRAP)
      next = nir_iand_imm(&b, next, 31);
   nir_break_if(&b, nir_ieq_imm(&b, next, 64));
   backedge(&b, loop, i, next);
   nir_pop_loop(&b, loop);
   if (kind != NO_JOIN)
      barrier(&b, nir_var_mem_shared);
   nir_opt_copy_prop(b.shader);
   CHECK(remove_tile_fill_barriers(b.shader) == (kind == DISJOINT));
   unsigned barriers = 0;
   nir_foreach_block(block, b.impl)
      nir_foreach_instr(instr, block)
         barriers += instr->type == nir_instr_type_intrinsic &&
                     nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_barrier;
   CHECK(barriers == (kind == DISJOINT ? 1 : kind == NO_JOIN ? 2 : 3));
   ralloc_free(b.shader);
}

/* The last legal dword is exactly 32764. One more iteration, an unknown
 * starting value or a wider group must leave the zero selection intact. */
static void
check_bound(unsigned trips, unsigned height, bool dynamic, bool folds)
{
   nir_builder b = fixture();
   b.shader->info.workgroup_size[1] = height;
   nir_def *y = nir_channel(&b, nir_load_local_invocation_id(&b), 1);
   nir_def *init = dynamic ? nir_load_local_invocation_index(&b) : nir_imm_int(&b, 0);
   nir_loop *loop = nir_push_loop(&b);
   nir_phi_instr *i = counter(&b, loop, init);
   nir_def *base = nir_iadd(&b, nir_ishl_imm(&b, y, 10), &i->def);
   nir_def *offset = nir_ishl_imm(&b, base, 2);
   nir_def *ok = nir_uge(&b, nir_imm_int(&b, 32764), offset);
   nir_def *select = nir_bcsel(&b, ok, offset, nir_imm_int(&b, 0));
   nir_load_shared(&b, 1, 32, select, .align_mul = 4);
   nir_def *next = nir_iand_imm(&b, nir_iadd_imm(&b, &i->def, 1), 65535);
   nir_break_if(&b, nir_ieq_imm(&b, next, trips));
   backedge(&b, loop, i, next);
   nir_pop_loop(&b, loop);
   nir_opt_copy_prop(b.shader);
   CHECK(tighten_tile_bounds(b.shader) == folds);
   nir_src condition = nir_def_as_alu(select)->src[0].src;
   CHECK(folds ? nir_src_is_const(condition) && nir_src_as_bool(condition) : condition.ssa == ok);
   ralloc_free(b.shader);
}

static void
check_private(unsigned trips, unsigned mask, nir_op comparison, unsigned expected)
{
   nir_builder b = fixture();
   const struct glsl_type *row = glsl_array_type(glsl_vec2_type(), 16, 0);
   nir_variable *tile = nir_local_variable_create(b.impl, glsl_array_type(row, 16, 0), "acc");
   nir_def *zero = nir_imm_int(&b, 0);
   nir_loop *loop = nir_push_loop(&b);
   nir_phi_instr *i = counter(&b, loop, zero);
   nir_def *index = nir_umin_imm(&b, &i->def, 15);
   nir_deref_instr *d = nir_build_deref_array(&b, nir_build_deref_var(&b, tile), index);
   d = nir_build_deref_array(&b, d, index);
   nir_store_deref(&b, d, nir_imm_vec2(&b, 1, 2), 3);
   nir_def *value = nir_load_deref(&b, d);
   nir_store_shared(&b, value, zero, .align_mul = 8);
   nir_def *next = nir_iand_imm(&b, nir_iadd_imm(&b, &i->def, 1), mask);
   nir_def *exit = nir_build_alu2(&b, comparison, next, nir_imm_int(&b, trips));
   nir_break_if(&b, exit);
   backedge(&b, loop, i, next);
   nir_pop_loop(&b, loop);
   CHECK(tighten_tile_bounds(b.shader) == (expected < 16));
   CHECK(glsl_get_length(tile->type) == expected);
   CHECK(glsl_get_length(glsl_get_array_element(tile->type)) == expected);
   ralloc_free(b.shader);
}

/* Trace each multiply through the rewritten accumulator. Both shared
 * addresses in a pair must use the same counter, in program order. */
static void
check_chain(unsigned trips, bool pipeline)
{
   nir_builder b = fixture();
   nir_def *zero = nir_imm_int(&b, 0);
   nir_loop *loop = nir_push_loop(&b);
   nir_phi_instr *i = counter(&b, loop, zero);
   nir_phi_instr *acc = counter(&b, loop, zero);
   nir_def *byte = nir_ishl_imm(&b, &i->def, 2);
   nir_def *a = nir_load_shared(&b, 1, 32, byte, .align_mul = 4);
   nir_def *other = nir_iadd_imm(&b, byte, 4096);
   nir_def *v = nir_load_shared(&b, 1, 32, other, .align_mul = 4);
   nir_def *sum = nir_fadd(&b, nir_fmul(&b, a, v), &acc->def);
   nir_def *next = nir_iadd_imm(&b, &i->def, 1);
   nir_break_if(&b, nir_ieq_imm(&b, next, trips));
   backedge(&b, loop, i, next);
   backedge(&b, loop, acc, sum);
   nir_pop_loop(&b, loop);
   CHECK(pipeline_tile_reads(b.shader, loop) == pipeline);
   for (unsigned k = 0; k < (pipeline ? 8 : 1); ++k) {
      nir_alu_instr *inc = nir_def_as_alu(next);
      CHECK(inc->op == nir_op_iadd && nir_src_as_uint(inc->src[1].src) == 1);
      next = inc->src[0].src.ssa;
      nir_alu_instr *add = nir_def_as_alu(sum);
      CHECK(add->op == nir_op_fadd);
      nir_alu_instr *mul = nir_def_as_alu(add->src[0].src.ssa);
      CHECK(mul->op == nir_op_fmul);
      nir_def *first = nir_def_as_intrinsic(mul->src[0].src.ssa)->src[0].ssa;
      nir_def *second = nir_def_as_intrinsic(mul->src[1].src.ssa)->src[0].ssa;
      CHECK(nir_def_as_alu(second)->src[0].src.ssa == first);
      CHECK(nir_def_as_alu(first)->src[0].src.ssa == next);
      sum = add->src[1].src.ssa;
   }
   CHECK(next == &i->def && sum == &acc->def);
   ralloc_free(b.shader);
}

enum active_case { EQUAL, UNSIGNED, WRONG_START, WRONG_MASK, WRONG_STEP, WRONG_COMMIT, WRONG_GUARD };

static void
check_active(enum active_case kind)
{
   nir_builder b = fixture();
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *on = nir_ult_imm(&b, lane, 23);
   nir_def *off = nir_imm_false(&b);
   nir_def *init = nir_bcsel(&b, on, nir_imm_int(&b, kind == WRONG_START), lane);
   nir_loop *loop = nir_push_loop(&b);
   nir_phi_instr *i = counter(&b, loop, init);
   nir_phi_instr *live = counter(&b, loop, on);
   nir_def *guard = kind == WRONG_GUARD ? on : &live->def;
   nir_def *packed = nir_ushr_imm(&b, nir_ishl_imm(&b, &i->def, 3), 4);
   nir_def *addr = nir_iadd_imm(&b, nir_ishl_imm(&b, &i->def, 5), 12);
   nir_def *wrap = nir_iadd_imm(&b, addr, -1);
   nir_def *commit = kind == WRONG_COMMIT ? on : nir_iand(&b, &live->def, on);
   nir_def *next = nir_iadd_imm(&b, &i->def, kind == WRONG_STEP ? 2 : 1);
   next = nir_iand_imm(&b, next, kind == WRONG_MASK ? 3 : 65535);
   nir_def *keep = kind == UNSIGNED
      ? nir_bcsel(&b, commit, nir_ult_imm(&b, next, 4), off)
      : nir_inot(&b, nir_bcsel(&b, commit, nir_ieq_imm(&b, next, 4), off));
   nir_def *update = nir_bcsel(&b, commit, next, lane);
   nir_def *again = nir_iand(&b, commit, keep);
   nir_break_if(&b, nir_inot(&b, again));
   backedge(&b, loop, i, update);
   backedge(&b, loop, live, again);
   nir_pop_loop(&b, loop);
   nir_metadata_require(b.impl, nir_metadata_dominance);
   struct hash_table *ranges = _mesa_pointer_hash_table_create(NULL);
   unsigned budget = 256;
   struct piano_direct_intervals bounds = {0};
   uint8_t ref = storage_offset(&bounds, nir_get_scalar(addr, 0), b.shader->info.workgroup_size,
                                &budget, guard);
   CHECK((ref != UINT8_MAX) == (kind <= UNSIGNED));
   uint32_t upper = active_address_max(b.shader, ranges, addr, guard, 8);
   CHECK(kind <= UNSIGNED ? upper == 108 : upper > 108);
   CHECK(active_address_max(b.shader, ranges, wrap, guard, 8) == UINT32_MAX);
   _mesa_hash_table_destroy(ranges, NULL);
   CHECK(guarded_tile_max(packed, guard, 6) == (kind <= UNSIGNED ? 1 : UINT32_MAX));
   ralloc_free(b.shader);
}

enum frame_case { OFFSET, ALIAS, REPEATED, UNKNOWN, VOLATILE_LOAD, TAIL };

static void
check_frame(enum frame_case kind)
{
   nir_builder b = fixture();
   nir_variable *var = nir_local_variable_create(b.impl, glsl_array_type(glsl_uint_type(), 160, 0), "frame");
   nir_deref_instr *root = nir_build_deref_var(&b, var);
   nir_deref_instr *ptr = nir_build_deref_array_imm(&b, root, 120);
   nir_def *offset = nir_imm_int(&b, kind == ALIAS ? 480 : 16);
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_store_deref(&b, ptr, offset, 1);
   if (kind == REPEATED)
      nir_store_deref(&b, ptr, lane, 1);
   nir_def *value = nir_load_deref(&b, ptr);
   if (kind == VOLATILE_LOAD)
      nir_intrinsic_set_access(nir_def_as_intrinsic(value), ACCESS_VOLATILE);
   nir_def *word = nir_ushr_imm(&b, value, 2);
   nir_def *index = kind == TAIL ? nir_iand_imm(&b, lane, 7) :
                    kind == UNKNOWN ? nir_channel(&b, nir_load_workgroup_id(&b), 0) : word;
   nir_store_deref(&b, nir_build_deref_array(&b, root, index), lane, 1);
   CHECK(compact_private_frames(b.shader) == (kind == OFFSET || kind == TAIL));
   CHECK(tile_operand(word, nir_op_ushr, 0) == (kind == OFFSET ? offset : value));
   nir_deref_instr *load = nir_src_as_deref(nir_def_as_intrinsic(value)->src[0]);
   CHECK((nir_deref_instr_get_variable(load) != var) == (kind == TAIL));
   if (kind == TAIL)
      CHECK(nir_src_as_uint(load->arr.index) == 112);
   ralloc_free(b.shader);
}

static unsigned
count_ops(nir_builder *b, nir_intrinsic_op op)
{
   unsigned count = 0;
   nir_foreach_block(block, b->impl)
      nir_foreach_instr(instr, block)
         count += instr->type == nir_instr_type_intrinsic &&
                  nir_instr_as_intrinsic(instr)->intrinsic == op;
   return count;
}

static void
check_tile_vectors(unsigned words, unsigned stride, bool ordered, unsigned split, unsigned expected)
{
   nir_builder b = fixture();
   nir_def *base = nir_ishl_imm(&b, nir_load_local_invocation_index(&b), 6);
   nir_def *sum = nir_imm_int(&b, 0);
   for (unsigned i = 0; i < words; ++i) {
      if (i == split)
         barrier(&b, nir_var_mem_shared);
      nir_def *v = nir_load_shared(&b, 1, 32, base, .base = stride * i, .align_mul = 4,
                                   .access = ordered ? ACCESS_VOLATILE : 0);
      sum = nir_iadd(&b, sum, v);
   }
   nir_store_shared(&b, sum, base, .base = 8192, .align_mul = 4);
   const nir_load_store_vectorize_options opts = {
      .modes = nir_var_mem_shared,
      .callback = can_join_tile_reads,
   };
   nir_opt_load_store_vectorize(b.shader, &opts);
   nir_validate_shader(b.shader, "vectorized shared reads");
   CHECK(count_ops(&b, nir_intrinsic_load_shared) == expected);
   CHECK(count_ops(&b, nir_intrinsic_store_shared) == 1);
   CHECK(count_ops(&b, nir_intrinsic_barrier) == (split < words));
   ralloc_free(b.shader);
}

enum join_case { STRAIGHT_JOIN, EXIT_JOIN, BACKEDGE_JOIN, MERGED_JOIN, WITH_READ, WITH_WRITE,
                 WITH_VOTE, FIRST_GLOBAL, SECOND_GLOBAL, NO_FIRST };

static void
check_joins(enum join_case kind)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *offset = nir_ishl_imm(&b, x, 2);
   nir_def *condition = nir_ine_imm(&b, nir_channel(&b, nir_load_workgroup_id(&b), 0), 0);
   nir_loop *loop = kind == EXIT_JOIN || kind == BACKEDGE_JOIN ? nir_push_loop(&b) : NULL;
   if (kind == BACKEDGE_JOIN) {
      barrier(&b, nir_var_mem_shared);
      nir_store_shared(&b, x, offset, .align_mul = 4);
   }
   if (kind != NO_FIRST)
      barrier(&b, kind == FIRST_GLOBAL ? nir_var_mem_shared | nir_var_mem_ssbo : nir_var_mem_shared);
   if (loop) {
      nir_break_if(&b, condition);
      nir_pop_loop(&b, loop);
   }
   if (kind == MERGED_JOIN) {
      nir_if *branch = nir_push_if(&b, condition);
      nir_load_shared(&b, 1, 32, offset, .align_mul = 4);
      nir_pop_if(&b, branch);
   }
   if (kind == WITH_READ)
      nir_load_shared(&b, 1, 32, offset, .align_mul = 4);
   if (kind == WITH_WRITE)
      nir_store_shared(&b, x, offset, .align_mul = 4);
   if (kind == WITH_VOTE)
      nir_vote_any(&b, 1, condition);
   nir_iadd_imm(&b, x, 7);
   if (kind != BACKEDGE_JOIN)
      barrier(&b, kind == SECOND_GLOBAL ? nir_var_mem_ssbo | nir_var_mem_shared : nir_var_mem_shared);
   bool remove = kind == STRAIGHT_JOIN || kind == EXIT_JOIN;
   CHECK(merge_tile_joins(b.shader) == remove);
   CHECK(count_ops(&b, nir_intrinsic_barrier) == (remove || kind == NO_FIRST ? 1 : 2));
   ralloc_free(b.shader);
}

enum count_case { BINARY_SCAN, NOT_BINARY, BAD_ENABLE, BAD_CHAIN, DIFFERENT_BIT, SUBTRACT, HALF_WAVE };

static void
check_counts(enum count_case kind, unsigned size)
{
   nir_builder b = fixture();
   b.shader->info.workgroup_size[0] = size;
   b.shader->info.workgroup_size[1] = 1;
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *lane = nir_iand_imm(&b, x, 31);
   nir_def *bit = kind == NOT_BINARY ? x : nir_b2i32(&b, nir_ine_imm(&b, lane, 1));
   nir_def *byte = nir_ishl_imm(&b, x, 2);
   nir_def *data = bit, *prefix = NULL;
   for (unsigned i = 0; i < 10; ++i) {
      unsigned step = 1u << (i % 5);
      nir_def *enable = nir_uge_imm(&b, lane, step);
      nir_def *peer = i < 5 ? nir_bcsel(&b, enable, nir_iadd_imm(&b, x, -step), x)
                            : nir_iand_imm(&b, nir_ixor(&b, x, nir_imm_int(&b, step)), ~(step - 1));
      if (kind == BAD_ENABLE && i == 3)
         enable = nir_uge_imm(&b, lane, step + 1);
      if (i == 5) {
         prefix = data;
         data = kind == DIFFERENT_BIT ? nir_b2i32(&b, enable) : bit;
      }
      if (kind == BAD_CHAIN && i == 2)
         data = bit;
      nir_store_shared(&b, data, byte, .align_mul = 4);
      barrier(&b, nir_var_mem_shared);
      nir_def *v = nir_load_shared(&b, 1, 32, nir_ishl_imm(&b, peer, 2), .align_mul = 4);
      barrier(&b, nir_var_mem_shared);
      nir_def *sum = kind == SUBTRACT && i == 9 ? nir_isub(&b, data, v) : nir_iadd(&b, data, v);
      data = i < 5 ? nir_bcsel(&b, enable, sum, data) : sum;
   }
   nir_store_shared(&b, nir_iadd(&b, data, prefix), nir_iadd_imm(&b, byte, 8192), .align_mul = 4);
   CHECK(lower_tile_exchanges(b.shader, kind == HALF_WAVE ? 32 : 64));
   nir_opt_dce(b.shader);
   CHECK(count_ops(&b, nir_intrinsic_ballot) == (kind == BINARY_SCAN));
   CHECK(count_ops(&b, nir_intrinsic_barrier) == 2);
   CHECK(count_ops(&b, nir_intrinsic_store_shared) == 2);
   if (kind == BINARY_SCAN) {
      CHECK(!count_ops(&b, nir_intrinsic_shuffle_up));
      CHECK(!count_ops(&b, nir_intrinsic_shuffle_xor));
   }
   ralloc_free(b.shader);
}

enum exchange_case { SUM, SCAN, CROSS, PARTIAL, DUPLICATE, MIXED, CLOBBER, DIFFERENCE, UNALIGNED };

static void
check_exchange(enum exchange_case kind)
{
   nir_builder b = fixture();
   b.shader->info.workgroup_size[0] = kind == PARTIAL ? 48 : 64;
   b.shader->info.workgroup_size[1] = 1;
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *byte = nir_ishl_imm(&b, kind == DUPLICATE ? nir_iand_imm(&b, x, 31) : x, 2);
   if (kind == UNALIGNED)
      byte = nir_iadd_imm(&b, byte, 1);
   nir_def *data = x;
   for (unsigned k = 1; k <= 4; k *= 2) {
      nir_def *peer = nir_ixor(&b, x, nir_imm_int(&b, kind == CROSS ? 32 : k));
      peer = nir_iand_imm(&b, peer, ~(k - 1));
      if (kind == SCAN) {
         nir_def *lane = nir_iand_imm(&b, x, 31);
         peer = nir_bcsel(&b, nir_uge_imm(&b, lane, k), nir_iadd_imm(&b, x, -k), x);
      }
      nir_def *read = nir_ishl_imm(&b, peer, 2);
      nir_store_shared(&b, data, byte, .align_mul = 1);
      barrier(&b, kind == MIXED ? nir_var_mem_shared | nir_var_mem_ssbo : nir_var_mem_shared);
      if (kind == CLOBBER)
         nir_store_shared(&b, x, byte, .align_mul = 1);
      nir_def *v = nir_load_shared(&b, 1, 32, read, .align_mul = 4);
      barrier(&b, nir_var_mem_shared);
      data = kind == DIFFERENCE ? nir_isub(&b, data, v) : nir_iadd(&b, data, v);
   }
   bool expect = kind == SUM || kind == SCAN;
   CHECK(lower_tile_exchanges(b.shader, 64) == expect);
   if (expect) {
      unsigned delta = 1;
      nir_foreach_block(block, b.impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic == nir_intrinsic_shuffle_up || intr->intrinsic == nir_intrinsic_shuffle_xor) {
               CHECK(nir_src_is_const(intr->src[1]) && nir_src_as_uint(intr->src[1]) == delta);
               delta <<= 1;
            } else if (intr->intrinsic == nir_intrinsic_store_shared) {
               CHECK(delta == 4 && intr->src[1].ssa == byte);
            }
         }
      }
   }
   CHECK(count_ops(&b, nir_intrinsic_barrier) == (expect ? 2 : 6));
   CHECK(count_ops(&b, nir_intrinsic_shuffle_xor) == (kind == SUM ? 3 : 0));
   CHECK(count_ops(&b, nir_intrinsic_shuffle_up) == (kind == SCAN ? 3 : 0));
   CHECK(count_ops(&b, nir_intrinsic_load_shared) == (expect ? 0 : 3));
   CHECK(count_ops(&b, nir_intrinsic_store_shared) == (expect ? 1 : kind == CLOBBER ? 6 : 3));
   ralloc_free(b.shader);
}

static void
check_guarded_store(unsigned second, bool join, bool merge)
{
   nir_builder b = fixture();
   b.shader->info.workgroup_size[0] = 64;
   b.shader->info.workgroup_size[1] = 1;
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *byte = nir_ishl_imm(&b, x, 2);
   nir_def *pred = nir_ult_imm(&b, x, 32);
   barrier(&b, nir_var_mem_shared);
   for (unsigned k = 0; k < 2; ++k) {
      nir_if *branch = nir_push_if(&b, pred);
      nir_store_shared(&b, x, byte, .align_mul = 4, .base = k * second);
      nir_pop_if(&b, branch);
      if (!k || join)
         barrier(&b, nir_var_mem_shared);
   }
   CHECK(lower_tile_exchanges(b.shader, 64) == merge);
   CHECK(count_ops(&b, nir_intrinsic_barrier) == 2 + join - merge);
   CHECK(count_ops(&b, nir_intrinsic_store_shared) == 2);
   ralloc_free(b.shader);
}

enum feedback { MASKED, GUARDED, NESTED, BOOLEAN, EXPOSED, STALE, CROSS_LANE, INVERTED };

static void
check_feedback(enum feedback kind)
{
   nir_builder b = fixture();
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_loop *loop = nir_push_loop(&b);
   nir_phi_instr *old = counter(&b, loop, zero);
   nir_def *live = nir_ult_imm(&b, lane, 32);
   nir_def *sel = nir_bcsel(&b, live, lane, &old->def);
   nir_def *out = kind == STALE ? &old->def : sel;
   if (kind == CROSS_LANE)
      out = nir_shuffle_xor(&b, out, nir_imm_int(&b, 32));
   out = nir_iadd_imm(&b, out, 7);
   if (kind == BOOLEAN)
      out = nir_b2i32(&b, nir_iand(&b, nir_ieq_imm(&b, out, 7), live));
   else if (kind == INVERTED)
      out = nir_bcsel(&b, live, zero, out);
   else if (kind != EXPOSED && kind != GUARDED && kind != NESTED)
      out = nir_bcsel(&b, live, out, zero);
   if (kind == GUARDED || kind == NESTED)
      nir_push_if(&b, live);
   if (kind == NESTED)
      nir_push_if(&b, nir_ine(&b, lane, zero));
   nir_store_shared(&b, out, nir_ishl_imm(&b, lane, 2), .align_mul = 4);
   if (kind == NESTED)
      nir_pop_if(&b, NULL);
   if (kind == GUARDED || kind == NESTED)
      nir_pop_if(&b, NULL);
   nir_break_if(&b, live);
   backedge(&b, loop, old, sel);
   nir_pop_loop(&b, loop);
   CHECK(drop_inactive_tiles(b.shader) == (kind <= BOOLEAN));
   ralloc_free(b.shader);
}

static void
check_induction(bool counted, uint64_t start, uint64_t limit, bool inverted, bool expect)
{
   nir_builder b = fixture();
   nir_def *init = nir_imm_int64(&b, start);
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *live = nir_ine_imm(&b, lane, 0);
   nir_loop *loop = nir_push_loop(&b);
   nir_phi_instr *i = counter(&b, loop, init);
   nir_def *guard = nir_iand(&b, live, nir_ult(&b, &i->def, nir_imm_int64(&b, limit)));
   if (inverted)
      guard = nir_inot(&b, guard);
   nir_def *update;
   if (counted) {
      nir_if *branch = nir_push_if(&b, guard);
      nir_def *next = nir_iadd(&b, &i->def, nir_u2u64(&b, nir_bit_count(&b, lane)));
      nir_push_else(&b, branch);
      nir_pop_if(&b, branch);
      update = nir_if_phi(&b, next, &i->def);
   } else {
      update = nir_iadd(&b, &i->def, nir_b2i64(&b, guard));
   }
   nir_break_if(&b, nir_inot(&b, live));
   backedge(&b, loop, i, update);
   nir_pop_loop(&b, loop);
   nir_def *out = nir_u2u32(&b, &i->def);
   CHECK(nir_shader_phi_pass(b.shader, narrow_tile_index, nir_metadata_control_flow, NULL) == expect);
   nir_def *narrow = tile_operand(tile_operand(out, nir_op_u2u32, 0), nir_op_u2u64, 0);
   CHECK(!expect || (narrow && narrow->bit_size == 32 && nir_def_instr_type(narrow) == nir_instr_type_phi));
   ralloc_free(b.shader);
}

static void
vote_exit(nir_builder *b, nir_def *zero, nir_def *address, nir_def *live)
{
   nir_store_shared(b, zero, address, .align_mul = 4, .access = ACCESS_ATOMIC);
   barrier(b, nir_var_mem_shared);
   nir_shared_atomic(b, 32, address, nir_b2i32(b, live), .atomic_op = nir_atomic_op_ior);
   barrier(b, nir_var_mem_shared);
   nir_def *result = nir_load_shared(b, 1, 32, address, .align_mul = 4, .access = ACCESS_ATOMIC);
   barrier(b, nir_var_mem_shared);
   nir_break_if(b, nir_ieq(b, result, zero));
}

static void
check_vote_joins(bool global, bool other_shared)
{
   nir_builder b = fixture();
   nir_def *init = nir_ult_imm(&b, nir_load_local_invocation_index(&b), 32);
   nir_def *zero = nir_imm_int(&b, 0);
   if (other_shared)
      nir_load_shared(&b, 1, 32, zero, .align_mul = 4);
   barrier(&b, global ? nir_var_mem_global : nir_var_mem_shared);
   nir_loop *loop = nir_push_loop(&b);
   nir_phi_instr *live = counter(&b, loop, init);
   vote_exit(&b, zero, zero, &live->def);
   barrier(&b, global ? nir_var_mem_global : nir_var_mem_shared);
   backedge(&b, loop, live, nir_imm_false(&b));
   nir_pop_loop(&b, loop);
   bool match = !global && !other_shared;
   CHECK(fold_vote_entry_joins(b.shader) == match);
   CHECK(count_ops(&b, nir_intrinsic_barrier) == (match ? 3 : 5));
   CHECK(!fold_vote_entry_joins(b.shader));
   nir_validate_shader(b.shader, "vote loop joins");
   ralloc_free(b.shader);
}

enum trip_case { SHORT_TRIP, WIDE_TRIP, EMPTY_POSSIBLE, ZERO_LIMIT, LIMIT_WRAP, BAD_TRUNCATION,
                 NONZERO_START, SKIP_STEP, UNGUARDED_STEP, ENTRY_READ, LATCH_READ, HEADER_READ,
                 EXTRA_BREAK };

static void
check_trips(enum trip_case kind)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *init = nir_ult_imm(&b, x, 32);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *start = kind == NONZERO_START ? nir_imm_int(&b, 1) : zero;
   nir_def *addr = nir_imm_int(&b, 8192);
   nir_loop *parent = nir_push_loop(&b);
   nir_phi_instr *outer = counter(&b, parent, init);
   vote_exit(&b, zero, addr, &outer->def);
   if (kind == ENTRY_READ)
      nir_load_shared(&b, 1, 32, addr, .align_mul = 4);
   nir_loop *loop = nir_push_loop(&b);
   nir_phi_instr *live = counter(&b, loop, kind == EMPTY_POSSIBLE ? init : &outer->def);
   nir_phi_instr *i = counter(&b, loop, start);
   if (kind == HEADER_READ)
      nir_load_shared(&b, 1, 32, addr, .align_mul = 4);
   vote_exit(&b, zero, addr, &live->def);
   if (kind == EXTRA_BREAK)
      nir_break_if(&b, init);
   barrier(&b, nir_var_mem_shared);
   nir_if *branch = nir_push_if(&b, &live->def);
   if (kind == LATCH_READ)
      nir_load_shared(&b, 1, 32, addr, .align_mul = 4);
   nir_pop_if(&b, branch);
   nir_def *add = nir_iadd_imm(&b, &i->def, kind == SKIP_STEP ? 2 : 1);
   nir_def *next = kind == WIDE_TRIP ? add :
                   nir_iand_imm(&b, add, kind == BAD_TRUNCATION ? 0xfffd : 0xffff);
   uint32_t limit = kind == ZERO_LIMIT ? 0 : kind == LIMIT_WRAP ? 65536 : 5;
   nir_def *step = nir_iand(&b, &live->def, nir_ine_imm(&b, next, limit));
   nir_def *update = kind == WIDE_TRIP ? nir_iadd(&b, &i->def, nir_b2i32(&b, &live->def)) :
                     kind == UNGUARDED_STEP ? next : nir_bcsel(&b, &live->def, next, &i->def);
   backedge(&b, loop, i, update);
   backedge(&b, loop, live, step);
   nir_pop_loop(&b, loop);
   backedge(&b, parent, outer, nir_imm_false(&b));
   nir_pop_loop(&b, parent);
   bool expect = kind <= WIDE_TRIP;
   CHECK(count_tile_votes(b.shader) == expect);
   CHECK(count_ops(&b, nir_intrinsic_shared_atomic) == 2 - expect);
   CHECK(count_ops(&b, nir_intrinsic_barrier) == 7 - 2 * expect);
   CHECK(count_ops(&b, nir_intrinsic_store_shared) == 2);
   CHECK(!count_tile_votes(b.shader));
   ralloc_free(b.shader);
}

static void
check_rejoin(bool inverse, bool same)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *live = nir_ult_imm(&b, x, 32);
   nir_def *cond = nir_ine_imm(&b, x, 0);
   nir_def *a = nir_iand(&b, live, cond);
   nir_def *c = nir_iand(&b, same ? live : cond, inverse ? nir_inot(&b, cond) : cond);
   nir_def *use = nir_b2i32(&b, nir_ior(&b, a, c));
   CHECK(nir_shader_alu_pass(b.shader, rejoin_tile_mask, nir_metadata_control_flow, NULL)
         == (inverse && same));
   CHECK((tile_operand(use, nir_op_b2i32, 0) == live) == (inverse && same));
   ralloc_free(b.shader);
}

enum completion_case { PARTITION, REVERSED_TEST, WRONG_EXIT, EARLY_EXIT, LOST_LANES,
                       WRONG_INITIAL, WRONG_REDUCTION, LITERAL_ZERO, LITERAL_ONE };

static void
check_completion(enum completion_case kind)
{
   nir_builder b = fixture();
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *initial = nir_ult_imm(&b, lane, 32);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *one = nir_imm_int(&b, 1);
   nir_def *address = nir_imm_int(&b, 10752);
   nir_def *start = nir_imm_bool(&b, kind == WRONG_INITIAL);
   nir_loop *loop = nir_push_loop(&b);
   nir_phi_instr *live = counter(&b, loop, initial);
   nir_phi_instr *done = counter(&b, loop, start);
   nir_store_shared(&b, zero, address, .align_mul = 4, .access = ACCESS_ATOMIC);
   barrier(&b, nir_var_mem_shared);
   nir_def *bit = kind == LITERAL_ZERO ? zero : kind == LITERAL_ONE ? one : nir_b2i32(&b, &live->def);
   nir_shared_atomic(&b, 32, address, bit,
                     .atomic_op = kind == WRONG_REDUCTION ? nir_atomic_op_ixor : nir_atomic_op_ior);
   barrier(&b, nir_var_mem_shared);
   nir_def *word = nir_load_shared(&b, 1, 32, address, .align_mul = 4, .access = ACCESS_ATOMIC);
   barrier(&b, nir_var_mem_shared);
   nir_break_if(&b, nir_ieq(&b, word, kind == WRONG_EXIT ? one : zero));
   if (kind == EARLY_EXIT)
      nir_break_if(&b, initial);
   nir_def *keep = nir_ine_imm(&b, lane, 2);
   nir_def *stop = nir_inot(&b, keep);
   nir_def *next = nir_iand(&b, &live->def, kind == REVERSED_TEST ? stop : keep);
   nir_def *retire = nir_iand(&b, &live->def, kind == LOST_LANES ? keep :
                              kind == REVERSED_TEST ? keep : stop);
   nir_def *update = nir_ior(&b, retire, &done->def);
   backedge(&b, loop, done, update);
   backedge(&b, loop, live, next);
   nir_pop_loop(&b, loop);
   nir_def *out = nir_b2i32(&b, &done->def);
   CHECK(fold_empty_tile_votes(b.shader) == (kind == LITERAL_ZERO));
   CHECK(forward_tile_completion(b.shader) == (kind <= REVERSED_TEST));
   CHECK(tile_operand(out, nir_op_b2i32, 0) == (kind <= REVERSED_TEST ? initial : &done->def));
   CHECK(tile_operand(update, nir_op_ior, 1) == &done->def);
   CHECK(!forward_tile_completion(b.shader));
   ralloc_free(b.shader);
}

enum export_case { MATCH_EXPORTS, WRONG_EXPORT_VALUE, WRONG_EXPORT_ADDRESS,
                   WRONG_EXPORT_ACCESS, MISSING_EXPORT, EXPORT_FENCE, LARGE_EXPORT, EXPORT_CARRY };

static void
check_exports(enum export_case kind, bool single_group, bool fold)
{
   nir_builder b = fixture();
   b.shader->info.shared_size = 16384 + (single_group ? 4 : 0);
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *base = nir_imm_int64(&b, 1024), *zero = nir_imm_int(&b, 0);
   nir_def *guards[4], *inputs[4];
   for (unsigned j = 0; j < 4; ++j) {
      inputs[j] = nir_iadd_imm(&b, lane, j);
      guards[j] = nir_ult_imm(&b, lane, j + 1);
   }
   nir_if *branch = nir_push_if(&b, guards[0]);
   for (unsigned edge = 0; edge < 2; ++edge) {
      if (edge)
         nir_push_else(&b, branch);
      for (unsigned j = 0; j < 4; ++j) {
         if (edge)
            nir_push_if(&b, guards[j]);
         nir_def *prev = inputs[j];
         for (unsigned k = 0; k < 4; ++k) {
            bool change = edge && j == 2 && k == 1;
            nir_def *x = nir_ixor(&b, kind == EXPORT_CARRY ? prev : inputs[j], nir_imm_int(&b, k));
            if (kind == LARGE_EXPORT)
               for (unsigned m = 0; m < 20; m++)
                  x = nir_iadd(&b, x, lane);
            prev = x;
            nir_push_if(&b, nir_ult(&b, x, lane));
            nir_push_else(&b, NULL);
            if (change && kind == EXPORT_FENCE)
               barrier(&b, nir_var_mem_global);
            if (!change || kind != MISSING_EXPORT)
               nir_store_global_offset(&b, change && kind == WRONG_EXPORT_VALUE ? lane : x,
                                       base, change && kind == WRONG_EXPORT_ADDRESS ? x : zero,
                                       .align_mul = 4,
                                       .access = change && kind == WRONG_EXPORT_ACCESS ? ACCESS_VOLATILE : 0);
            nir_pop_if(&b, NULL);
         }
         if (edge)
            nir_pop_if(&b, NULL);
      }
   }
   nir_pop_if(&b, branch);
   nir_validate_shader(b.shader, "before export folding");
   /* A carry between components prevents rolling, but is preserved by
    * sharing the entire edge body in its original order. */
   bool rolled = kind == LARGE_EXPORT && single_group && fold;
   bool match = kind == MATCH_EXPORTS || kind == LARGE_EXPORT || (single_group && kind == EXPORT_CARRY);
   CHECK(compact_exports(b.shader, 32768, fold) == match);
   nir_validate_shader(b.shader, "after export folding");
   b.impl = nir_shader_get_entrypoint(b.shader);
   CHECK(count_ops(&b, nir_intrinsic_store_global_offset) ==
         (match ? (rolled ? 4 : single_group ? 16 : 1) : kind == MISSING_EXPORT ? 31 : 32));
   unsigned loops = 0, edges = 0;
   nir_foreach_block(p, b.impl) {
      loops += nir_block_get_following_loop(p) != NULL;
      nir_if *edge = nir_block_get_following_if(p);
      if (match && single_group && edge && p->cf_node.parent == &b.impl->cf_node) {
         CHECK(tile_operand(edge->condition.ssa, nir_op_ior, 0));
         edges++;
      }
   }
   CHECK(loops == (rolled ? 1 : match && !single_group ? 2 : 0));
   CHECK(edges == (match && single_group && !rolled ? 4 : 0));
   ralloc_free(b.shader);
}

enum remainder_case { SAME_NEST, OTHER_OP, OTHER_EFFECT, NONUNIFORM_EXIT, OTHER_BACKEDGE };

static nir_def *
remainder_nest(nir_builder *b, nir_def *seed, nir_def *one, nir_def *two,
               nir_def *address, enum remainder_case kind)
{
   nir_loop *inner = nir_push_loop(b);
   nir_phi_instr *p = counter(b, inner, seed);
   nir_break_if(b, nir_uge(b, &p->def, two));
   nir_def *value = kind == OTHER_OP ? nir_ixor(b, &p->def, one) : nir_iadd(b, &p->def, one);
   nir_store_shared(b, value, address, .align_mul = 4, .base = kind == OTHER_EFFECT ? 4 : 0);
   backedge(b, inner, p, kind == OTHER_BACKEDGE ? &p->def : value);
   nir_pop_loop(b, inner);
   return &p->def;
}

static void
check_remainder(enum remainder_case kind)
{
   nir_builder b = fixture();
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *zero = nir_imm_int(&b, 0), *one = nir_imm_int(&b, 1), *two = nir_imm_int(&b, 2);
   nir_def *address = nir_imm_int(&b, 7680);
   nir_def *dst = nir_ishl_imm(&b, lane, 2);
   nir_def *initial = nir_ine(&b, lane, zero);
   nir_loop *outer = nir_push_loop(&b);
   nir_phi_instr *active = counter(&b, outer, initial);
   nir_store_shared(&b, zero, address, .align_mul = 4, .access = ACCESS_ATOMIC);
   barrier(&b, nir_var_mem_shared);
   nir_shared_atomic(&b, 32, address, nir_b2i32(&b, &active->def), .atomic_op = nir_atomic_op_ior);
   barrier(&b, nir_var_mem_shared);
   nir_def *vote = nir_load_shared(&b, 1, 32, address, .align_mul = 4, .access = ACCESS_ATOMIC);
   barrier(&b, nir_var_mem_shared);
   nir_break_if(&b, nir_ieq(&b, kind == NONUNIFORM_EXIT ? lane : vote, zero));
   nir_def *v = remainder_nest(&b, zero, one, two, dst, SAME_NEST);
   backedge(&b, outer, active, nir_ult(&b, v, two));
   nir_pop_loop(&b, outer);
   nir_def *final = remainder_nest(&b, one, one, two, dst, kind);
   nir_store_shared(&b, final, dst, .align_mul = 4);
   nir_validate_shader(b.shader, "before remainder");
   CHECK(roll_tile_remainder(b.shader) == (kind == SAME_NEST));
   nir_validate_shader(b.shader, "after remainder");
   CHECK(count_ops(&b, nir_intrinsic_store_shared) == (kind == SAME_NEST ? 3 : 4));
   CHECK(!roll_tile_remainder(b.shader));
   ralloc_free(b.shader);
}

enum empty_case { EMPTY_MASK, NONEMPTY_MASK, UNKNOWN_MASK, BREAK_LIVE, DIFFERENT_TEST,
                  MIXED_SCOPE, OTHER_ADDRESS, NO_PUBLICATION, LATE_EXIT };

static void
check_empty_vote(enum empty_case kind)
{
   nir_builder b = fixture();
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *address = nir_imm_int(&b, 7680);
   nir_def *other = nir_imm_int(&b, 7684);
   nir_def *initial = kind == UNKNOWN_MASK ? nir_ine_imm(&b, lane, 0) :
                                           nir_imm_bool(&b, kind == NONEMPTY_MASK);
   nir_loop *loop = nir_push_loop(&b);
   nir_phi_instr *active = counter(&b, loop, initial);
   nir_store_shared(&b, zero, address, .align_mul = 4, .access = ACCESS_ATOMIC);
   barrier(&b, nir_var_mem_shared);
   nir_shared_atomic(&b, 32, address, nir_b2i32(&b, &active->def), .atomic_op = nir_atomic_op_ior);
   if (kind != NO_PUBLICATION)
      barrier(&b, kind == MIXED_SCOPE ? nir_var_mem_shared | nir_var_mem_ssbo : nir_var_mem_shared);
   nir_def *result = nir_load_shared(&b, 1, 32, kind == OTHER_ADDRESS ? other : address,
                                     .align_mul = 4, .access = ACCESS_ATOMIC);
   barrier(&b, nir_var_mem_shared);
   if (kind == LATE_EXIT) {
      nir_push_if(&b, &active->def);
      nir_store_shared(&b, lane, other, .align_mul = 4);
      nir_pop_if(&b, NULL);
   }
   nir_break_if(&b, kind == BREAK_LIVE ? nir_ine(&b, result, zero) :
                     nir_ieq(&b, kind == DIFFERENT_TEST ? lane : result, zero));
   backedge(&b, loop, active, nir_inot(&b, &active->def));
   nir_pop_loop(&b, loop);
   CHECK(fold_empty_tile_votes(b.shader) == (kind == EMPTY_MASK));
   CHECK(count_ops(&b, nir_intrinsic_shared_atomic) == (kind != EMPTY_MASK));
   if (kind == EMPTY_MASK) {
      nir_opt_constant_folding(b.shader);
      nir_opt_dead_cf(b.shader);
      CHECK(count_ops(&b, nir_intrinsic_store_shared) == 1);
      CHECK(count_ops(&b, nir_intrinsic_barrier) == 3);
      CHECK(!count_ops(&b, nir_intrinsic_load_shared));
   }
   ralloc_free(b.shader);
}

enum vote_case { DEDICATED, VISIBLE, NO_SPACE, NONLINEAR, USED_OR, XOR_OP, NOT_BOOL,
                 NONZERO, WRONG_WORD, UNALIGNED_WORD, OUTSIDE_WORD, ORDERED_VOTE,
                 MIXED_VOTE, MISSING_JOIN, TWO_DIM, THREE_DIM, INTERPOSED };

static void
check_vote(enum vote_case kind, unsigned size, unsigned bytes)
{
   nir_builder b = fixture();
   b.shader->info.workgroup_size[0] = size;
   b.shader->info.workgroup_size[1] = 1;
   if (kind == TWO_DIM || kind == THREE_DIM) {
      b.shader->info.workgroup_size[0] = 8;
      b.shader->info.workgroup_size[kind == TWO_DIM ? 1 : 2] = size / 8;
   }
   if (kind == NONLINEAR)
      nir_load_subgroup_invocation(&b);
   b.shader->info.shared_size = bytes;
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *live = nir_ine_imm(&b, lane, 0);
   nir_def *zero = nir_imm_int(&b, 0);
   unsigned pos = kind == UNALIGNED_WORD ? 3 : kind == OUTSIDE_WORD ? bytes : 4;
   nir_def *address = nir_imm_int(&b, pos);
   nir_store_shared(&b, kind == NONZERO ? lane : zero, zero, .base = pos, .align_mul = 4,
                    .access = ACCESS_ATOMIC);
   barrier(&b, nir_var_mem_shared);
   nir_def *vote = kind == NOT_BOOL ? lane : nir_b2i32(&b, live);
   nir_def *old = nir_shared_atomic(&b, 32, address, vote,
                                    .atomic_op = kind == XOR_OP ? nir_atomic_op_ixor : nir_atomic_op_ior);
   if (kind == INTERPOSED)
      nir_store_shared(&b, lane, zero, .align_mul = 4);
   barrier(&b, kind == MIXED_VOTE ? nir_var_mem_shared | nir_var_mem_ssbo : nir_var_mem_shared);
   nir_def *result = nir_load_shared(&b, 1, 32, kind == WRONG_WORD ? zero : address,
                                     .align_mul = 4, .access = kind == ORDERED_VOTE ?
                                        ACCESS_ATOMIC | ACCESS_VOLATILE : ACCESS_ATOMIC);
   if (kind != MISSING_JOIN)
      barrier(&b, nir_var_mem_shared);
   nir_iadd(&b, result, kind == USED_OR ? old : lane);
   const bool visible = kind == VISIBLE || kind == TWO_DIM || kind == THREE_DIM;
   if (visible || kind == NONLINEAR || kind == NO_SPACE)
      nir_load_shared(&b, 1, 32, address, .align_mul = 4);
   const bool expect = (kind == DEDICATED && (size <= 64 || (size <= 256 && size % 64 == 0))) ||
                       (visible && size == 128) || ((visible || kind <= NONLINEAR) && size <= 64);
   CHECK(lower_tile_votes(b.shader, 64, 32768, kind == VISIBLE, false) == expect);
   CHECK(count_ops(&b, nir_intrinsic_shared_atomic) == !expect);
   CHECK(count_ops(&b, nir_intrinsic_vote_any) == expect);
   CHECK(count_ops(&b, nir_intrinsic_barrier) == 3 - expect - (kind == MISSING_JOIN));
   CHECK(b.shader->info.shared_size == bytes + (expect && size == 128 && visible ? 8 : 0));
   if (expect) {
      unsigned stores = (size > 64) + (kind == DEDICATED ? 0 : 2);
      CHECK(count_ops(&b, nir_intrinsic_store_shared) == stores);
      if (kind == VISIBLE && size == 128) {
         /* The temporary store and two-word load must agree even after
          * ir3 encodes the signed 13-bit local-memory displacement. */
         unsigned writers = 0, reads = 0;
         NIR_PASS(_, b.shader, nir_opt_copy_prop);
         nir_foreach_block(block, b.impl) {
            nir_foreach_instr(instr, block) {
               if (instr->type != nir_instr_type_intrinsic)
                  continue;
               nir_intrinsic_instr *io = nir_instr_as_intrinsic(instr);
               if (io->intrinsic != nir_intrinsic_store_shared &&
                   io->intrinsic != nir_intrinsic_load_shared)
                  continue;
               CHECK(nir_intrinsic_base(io) < (1u << 12));
               uint32_t word;
               CHECK(lane_word(io, 0, 64, bytes + 8, &word));
               if (word == pos / 4)
                  continue;
               bool store = io->intrinsic == nir_intrinsic_store_shared;
               CHECK(io->num_components == (store ? 1 : 2));
               writers += store;
               reads += !store;
               for (unsigned x = 0; x < size; ++x) {
                  CHECK(lane_word(io, x, 64, bytes + 8, &word));
                  CHECK(word == bytes / 4 + (store ? x / 64 : 0));
               }
            }
         }
         CHECK(writers == 1 && reads == 1);
      }
      CHECK(count_ops(&b, nir_intrinsic_load_shared) == (size > 64) + (kind != DEDICATED));
   }
   ralloc_free(b.shader);
}

static void
check_private_select(unsigned n, unsigned x, unsigned y, bool ordered)
{
   nir_builder b = fixture();
   b.shader->info.shared_size = 0;
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *index = nir_bcsel(&b, nir_ine_imm(&b, lane, 0), nir_imm_int(&b, x), nir_imm_int(&b, y));
   nir_variable *var = nir_local_variable_create(b.impl, glsl_array_type(glsl_uint_type(), n, 0), "values");
   nir_deref_instr *item = nir_build_deref_array(&b, nir_build_deref_var(&b, var), index);
   nir_store_deref(&b, item, lane, 1);
   nir_def *load = nir_load_deref(&b, item);
   if (ordered)
      nir_intrinsic_set_access(nir_def_as_intrinsic(load), ACCESS_VOLATILE);
   nir_iadd(&b, lane, load);
   bool expect = !ordered && n <= 4 && x < n && y < n;
   CHECK(lower_private_vectors(b.shader) == expect);
   CHECK(count_ops(&b, nir_intrinsic_load_deref) == (expect ? n : 1));
   CHECK(count_ops(&b, nir_intrinsic_store_deref) == (expect ? n : 1));
   ralloc_free(b.shader);
}

enum window_case { WINDOWS, SAME_REGION, REENTER, ESCAPE_INDEX, ORDERED_WINDOW, NO_TAIL, NO_REGS };

static void
check_windows(enum window_case kind)
{
   nir_builder b = fixture();
   b.shader->info.workgroup_size[0] = 512;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.shared_size = kind == NO_TAIL ? 32768 : 2048;
   b.shader->info.uses_control_barrier = true;
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *idx = nir_umin_imm(&b, lane, kind == ESCAPE_INDEX ? 64 : 63);
   nir_def *on = nir_ult_imm(&b, lane, 40);
   const glsl_type *type = glsl_array_type(glsl_uint_type(), 64, 0);
   nir_variable *a = nir_local_variable_create(b.impl, type, "a");
   nir_variable *c = nir_local_variable_create(b.impl, type, "c");
   nir_loop *outer = kind == SAME_REGION ? nir_push_loop(&b) : NULL;
   for (unsigned i = 0; i < 2; ++i) {
      nir_if *branch = nir_push_if(&b, on);
      nir_deref_instr *ptr = nir_build_deref_array(&b, nir_build_deref_var(&b, i ? c : a), idx);
      nir_store_deref(&b, ptr, lane, 1);
      nir_def *v = nir_load_deref(&b, ptr);
      if (kind == ORDERED_WINDOW)
         nir_intrinsic_set_access(nir_def_as_intrinsic(v), ACCESS_VOLATILE);
      nir_store_shared(&b, v, nir_ishl_imm(&b, lane, 2), .align_mul = 4);
      nir_pop_if(&b, branch);
   }
   if (outer) {
      nir_break_if(&b, on);
      nir_pop_loop(&b, outer);
   }
   if (kind == REENTER)
      nir_load_deref(&b, nir_build_deref_array_imm(&b, nir_build_deref_var(&b, a), 0));
   struct private_windows plan = {0};
   CHECK(private_windows(b.shader, 32768, kind == NO_REGS ? 192 : 384, &plan) == (kind == WINDOWS));
   if (kind == WINDOWS) {
      CHECK(plan.count == 4 && plan.registers == 49);
      split_private_windows(b.shader, &plan);
      nir_validate_shader(b.shader, "disjoint windows");
      CHECK(b.shader->info.shared_size == 32768);
      CHECK(count_ops(&b, nir_intrinsic_store_shared) == 4);
      CHECK(count_ops(&b, nir_intrinsic_load_shared) == 2);
      CHECK(count_ops(&b, nir_intrinsic_load_deref) == 2);
   }
   ralloc_free(b.shader);
}

static void
check_pack(unsigned n, unsigned budget, bool bounded, bool ordered, bool expect)
{
   nir_builder b = fixture();
   b.shader->info.uses_control_barrier = true;
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *idx = nir_umin_imm(&b, lane, bounded ? n - 1 : n);
   const glsl_type *t = glsl_array_type(glsl_float_type(), n, 0);
   for (unsigned i = 0; i < 2; ++i) {
      nir_variable *var = nir_local_variable_create(b.impl, glsl_array_type(t, 1, 0), "row");
      nir_deref_instr *row = nir_build_deref_array_imm(&b, nir_build_deref_var(&b, var), 0);
      nir_deref_instr *d = nir_build_deref_array(&b, row, idx);
      nir_store_deref(&b, d, lane, 1);
      nir_def *v = nir_load_deref(&b, d);
      if (ordered)
         nir_intrinsic_set_access(nir_def_as_intrinsic(v), ACCESS_VOLATILE);
      nir_store_shared(&b, v, lane, .align_mul = 4);
   }
   CHECK(pack_private_arrays(b.shader, budget) == expect);
   CHECK(b.shader->scratch_size == (expect ? 8 * n : 0));
   CHECK(count_ops(&b, nir_intrinsic_store_scratch) == (expect ? 2 : 0));
   CHECK(count_ops(&b, nir_intrinsic_load_scratch) == (expect ? 2 : 0));
   ralloc_free(b.shader);
}

enum record_case { DENSE, INVERT, UNGUARDED, SHUFFLED, RAGGED, OUT_OF_RANGE,
                   ORDERED_RECORD, NO_END, NO_START, TAG_OVERLAP, TOO_WIDE, SHORT_GROUP };

static void
check_record(enum record_case kind, unsigned size)
{
   nir_builder b = fixture();
   b.shader->info.workgroup_size[0] = size;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.shared_size = 32 + 20 * size - (kind == SHORT_GROUP);
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *stride = nir_imm_int(&b, 20);
   nir_def *base = nir_imm_int(&b, 32);
   nir_def *write = nir_iadd(&b, base, nir_imul_imm(&b, x, kind == RAGGED ? 16 : 20));
   nir_store_shared(&b, nir_vec4(&b, x, x, x, x), write, .align_mul = 4);
   nir_store_shared(&b, x, write, .base = kind == TAG_OVERLAP ? 12 : 16, .align_mul = 4);
   if (kind != NO_START)
      barrier(&b, nir_var_mem_shared);
   nir_def *peer = kind == OUT_OF_RANGE ? nir_iadd_imm(&b, x, 1) : nir_iand_imm(&b, x, ~9u);
   nir_def *other = nir_iadd(&b, base, nir_imul(&b, peer, stride));
   nir_def *flag = nir_load_shared(&b, 1, 32, other, .base = 16, .align_mul = 4);
   nir_def *enabled = nir_ine_imm(&b, flag, 0);
   nir_def *index = nir_bcsel(&b, enabled, peer, x);
   nir_def *addr = nir_iadd(&b, base, nir_imul(&b, index, stride));
   nir_def *value = nir_load_shared(&b, 2, 32, addr, .align_mul = 4,
                                    .base = kind == TOO_WIDE ? 12 : 8,
                                    .access = kind == ORDERED_RECORD ? ACCESS_VOLATILE : 0);
   nir_def *v = nir_channel(&b, value, 0);
   if (kind == SHUFFLED)
      v = nir_shuffle_xor(&b, v, nir_imm_int(&b, 1));
   if (kind == UNGUARDED)
      nir_iadd(&b, v, x);
   nir_bcsel(&b, enabled, kind == INVERT ? x : v, kind == INVERT ? v : x);
   if (kind != NO_END)
      barrier(&b, nir_var_mem_shared);
   CHECK(forward_record_addresses(b.shader, 64) == (kind == DENSE));
   CHECK(nir_def_as_intrinsic(value)->src[0].ssa == (kind == DENSE ? other : addr));
   ralloc_free(b.shader);
}

static void
check_record_offset(unsigned fixed, unsigned mask, unsigned stride, unsigned bytes,
                    unsigned base, bool ordered, bool expected)
{
   nir_builder b = fixture();
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.shared_size = bytes;
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *peer = nir_ior(&b, nir_imm_int(&b, fixed), nir_iand_imm(&b, x, mask));
   nir_def *addr = nir_iadd(&b, nir_imm_int(&b, 8192), nir_imul(&b, peer, nir_imm_int(&b, stride)));
   nir_def *v = nir_load_shared(&b, 2, 32, addr, .base = base, .align_mul = 4,
                                .access = ordered ? ACCESS_VOLATILE : 0);
   nir_intrinsic_instr *load = nir_def_as_intrinsic(v);
   unsigned wave = 64;
   CHECK(nir_shader_intrinsics_pass(b.shader, factor_record_read, nir_metadata_control_flow, &wave)
         == expected);
   CHECK(nir_intrinsic_base(load) == (expected ? fixed * stride + base : base));
   CHECK(nir_intrinsic_base(load) < 4096);
   for (unsigned i = 0; i < 8; ++i) {
      unsigned budget = 64;
      uint32_t offset;
      CHECK(lane_value(nir_get_scalar(load->src[0].ssa, 0), i, wave, &budget, &offset));
      CHECK(offset + nir_intrinsic_base(load) == 8192 + ((i & mask) | fixed) * stride + base);
   }
   ralloc_free(b.shader);
}

enum option_case { DUPLICATE_OPTION, DISTINCT_OPTIONS, MISSING_VIEW, ORDERED_OPTION,
                   GUARDED_VECTOR, OPTION_BARRIER, OPTION_LOOP, OPTION_UBO };

static void
check_options(enum option_case kind)
{
   nir_builder b = fixture();
   nir_def *x = nir_channel(&b, nir_load_local_invocation_id(&b), 0);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *base = nir_imm_int64(&b, 0);
   nir_def *salt = nir_imm_int(&b, 123);
   nir_def *load[2], *wide = NULL;
   nir_block *where[2];
   unsigned flags[2];
   nir_loop *loop = kind == OPTION_LOOP ? nir_push_loop(&b) : NULL;
   for (unsigned i = 0; i < 2; ++i) {
      nir_if *branch = nir_push_if(&b, nir_ine_imm(&b, x, i));
      nir_def *slot = nir_imm_int(&b, i && kind == DISTINCT_OPTIONS);
      nir_def *desc = nir_bindless_resource_ir3(&b, 32, slot, .desc_set = PIANO_DIRECT_STORAGE_SET);
      flags[i] = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER |
                 (i && kind == ORDERED_OPTION ? ACCESS_VOLATILE : 0);
      load[i] = nir_load_ssbo(&b, i && kind == GUARDED_VECTOR ? 4 : 1, 32, desc, zero,
                              .access = flags[i], .align_mul = 4);
      where[i] = nir_def_block(load[i]);
      nir_def *v = nir_ixor(&b, nir_channel(&b, load[i], 0), nir_imul(&b, x, salt));
      if (i && kind == DUPLICATE_OPTION) {
         wide = nir_load_ssbo(&b, 4, 32, desc, x, .access = flags[i], .align_mul = 4);
         v = nir_iadd(&b, v, nir_channel(&b, wide, 2));
      }
      nir_store_global_offset(&b, v, base, zero, .align_mul = 4);
      nir_pop_if(&b, branch);
   }
   if (kind == OPTION_BARRIER)
      barrier(&b, nir_var_mem_shared);
   if (kind == OPTION_UBO)
      nir_load_ubo(&b, 1, 32, zero, x, .align_mul = 4, .range_base = 0, .range = 64);
   if (loop) {
      nir_break_if(&b, nir_ieq_imm(&b, x, 0));
      nir_pop_loop(&b, loop);
   }
   CHECK(schedule_air_options(b.shader, kind == MISSING_VIEW ? 0 : 3) == (kind == DUPLICATE_OPTION));
   CHECK(count_ops(&b, nir_intrinsic_load_ssbo) == (wide ? 3 : 2));
   if (wide) {
      CHECK(nir_def_block(wide) == where[1]);
      CHECK(nir_intrinsic_access(nir_def_as_intrinsic(wide)) == flags[1]);
   }
   for (unsigned i = 0; i < 2; ++i) {
      CHECK(nir_def_block(load[i]) == where[i]);
      CHECK(nir_intrinsic_access(nir_def_as_intrinsic(load[i])) == flags[i]);
   }
   ralloc_free(b.shader);
}

enum adjacent_case { ADJ_OK, ADJ_REVERSED, ADJ_SLOT, ADJ_LIMIT, ADJ_GAP, ADJ_SHORT,
                     ADJ_MISALIGNED, ADJ_VOLATILE, ADJ_UNCACHED, ADJ_TOO_FAR, ADJ_BRANCH,
                     ADJ_MONOTONE, ADJ_PREDICATE, ADJ_LIMIT_STRADDLE, ADJ_BASE };

static void
check_adjacent(enum adjacent_case kind, unsigned n)
{
   nir_builder b = fixture();
   nir_def *ubo = nir_imm_int(&b, PIANO_DIRECT_AIR_STORAGE_UBO);
   nir_def *len = nir_load_ubo(&b, 1, 32, ubo, nir_imm_int(&b, kind == ADJ_LIMIT ? 24 : 40),
                              .align_mul = 4, .range = 48);
   nir_def *bytes = nir_iand_imm(&b, len, ~3u);
   nir_def *sum = nir_imm_int(&b, 0);
   for (unsigned i = 0; i < n; ++i) {
      uint32_t byte = kind == ADJ_REVERSED ? (n - i) * 4 : (i + 1) * 4;
      if (kind == ADJ_TOO_FAR)
         byte += 1024;
      if (kind == ADJ_GAP)
         byte *= 2;
      if (kind == ADJ_MISALIGNED)
         byte += 2;
      nir_def *guard = nir_uge_imm(&b, bytes, byte + (kind == ADJ_SHORT ? 2 : 4));
      if (kind == ADJ_BRANCH && i)
         nir_push_if(&b, guard);
      nir_def *addr = nir_bcsel(&b, guard, nir_imm_int(&b, byte), nir_imm_int(&b, 0));
      nir_def *desc = nir_bindless_resource_ir3(&b, 32, nir_imm_int(&b, kind == ADJ_SLOT && i ? 0 : 1),
                                               .desc_set = PIANO_DIRECT_STORAGE_SET);
      nir_def *v = nir_load_ssbo(&b, 1, 32, desc, addr, .align_mul = 4,
                                .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER |
                                          (kind == ADJ_VOLATILE ? ACCESS_VOLATILE : 0));
      if (kind == ADJ_BRANCH && i)
         nir_pop_if(&b, NULL);
      else
         sum = nir_iadd(&b, sum, nir_bcsel(&b, guard, v, nir_imm_int(&b, 0)));
   }
   nir_store_shared(&b, sum, nir_imm_int(&b, 0), .align_mul = 4);
   uint8_t prefix[PIANO_DIRECT_BINDINGS] = {0};
   bool joined = join_adjacent_words(b.shader, kind == ADJ_UNCACHED ? 1 : 5, prefix);
   CHECK(joined == (kind <= ADJ_REVERSED));
   CHECK(prefix[2] == (joined ? n + 1 : 0));
   if (joined) {
      nir_opt_dce(b.shader);
      CHECK(count_ops(&b, nir_intrinsic_load_ssbo) == 1);
      nir_foreach_block(block, b.impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic == nir_intrinsic_load_ssbo)
               CHECK(intr->def.num_components == n && air_literal(intr->src[1].ssa, 4));
         }
      }
   }
   ralloc_free(b.shader);
}

static nir_def *
make_window_guard(nir_builder *b, nir_def *bytes, nir_def *base, uint32_t enough, uint32_t span)
{
   return nir_iand(b, nir_uge_imm(b, bytes, enough),
                   nir_uge(b, nir_iadd_imm(b, bytes, 0u - span), base));
}

static void
check_adjacent_window(enum adjacent_case kind, unsigned n, unsigned variant)
{
   nir_builder b = fixture();
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *other_lane = nir_channel(&b, nir_load_workgroup_id(&b), 0);
   nir_def *base = nir_imul_imm(&b, lane, 48);
   nir_def *other_base = nir_imul_imm(&b, other_lane, 48);
   nir_def *ubo = nir_imm_int(&b, PIANO_DIRECT_AIR_STORAGE_UBO);
   nir_def *len = nir_load_ubo(&b, 1, 32, ubo, nir_imm_int(&b, kind == ADJ_LIMIT ? 24 : 40),
                              .align_mul = 4, .range = 48);
   nir_def *bytes = nir_iand_imm(&b, len, ~3u);
   nir_def *extra = nir_ine_imm(&b, lane, 0);

   uint32_t span = 4u * n;
   uint32_t enough = kind == ADJ_SHORT ? 4u : span;
   nir_def *guard_base = (kind == ADJ_BASE && variant == 1) ? other_base : base;
   if (kind == ADJ_LIMIT_STRADDLE && variant == 0) {
      span = 48;
      enough = 48;
   } else if (kind == ADJ_LIMIT_STRADDLE && (variant == 1 || variant == 3)) {
      guard_base = nir_iadd_imm(&b, base, 4);
   } else if (kind == ADJ_LIMIT_STRADDLE && variant == 2) {
      span = 12;
      enough = 12;
   }

   nir_def *shared_guard = make_window_guard(&b, bytes, guard_base, enough, span);
   if (kind == ADJ_OK && variant == 2) {
      shared_guard = nir_iand(&b, extra, shared_guard);
   } else if (kind == ADJ_OK && variant == 3) {
      shared_guard = nir_iand(&b, nir_uge_imm(&b, bytes, span - 4),
                              nir_ult(&b, guard_base, nir_iadd_imm(&b, bytes, 0u - (span - 4))));
   } else if (kind == ADJ_OK && variant == 4) {
      nir_def *end = nir_iadd_imm(&b, guard_base, span);
      shared_guard = nir_iand(&b, nir_uge(&b, end, guard_base), nir_uge(&b, bytes, end));
   } else if (kind == ADJ_MONOTONE) {
      switch (variant) {
      case 0:
         shared_guard = nir_ior(&b, shared_guard, extra);
         break;
      case 1:
         shared_guard = nir_inot(&b, shared_guard);
         break;
      case 2:
         shared_guard = nir_ixor(&b, shared_guard, extra);
         break;
      case 3:
         shared_guard = nir_iand(&b, nir_uge_imm(&b, bytes, enough),
                                 nir_ige(&b, nir_iadd_imm(&b, bytes, 0u - span), guard_base));
         break;
      case 4:
         shared_guard = nir_uge(&b, bytes, nir_iadd_imm(&b, guard_base, span));
         break;
      default:
         shared_guard = nir_iand(&b, nir_uge_imm(&b, bytes, enough),
                                 nir_uge(&b, guard_base, nir_iadd_imm(&b, bytes, 0u - span)));
         break;
      }
   }

   nir_def *sum = nir_imm_int(&b, 0);
   for (unsigned i = 0; i < n; ++i) {
      uint32_t byte = kind == ADJ_REVERSED ? (n - 1 - i) * 4u : i * 4u;
      if (kind == ADJ_GAP)
         byte *= 2u;
      if (kind == ADJ_MISALIGNED)
         byte += 2u;
      if (kind == ADJ_LIMIT_STRADDLE && variant == 0)
         byte = 44u + i * 4u;
      nir_def *site_base = (kind == ADJ_BASE && variant == 0 && i) ? other_base : base;
      nir_def *off = byte ? nir_iadd_imm(&b, site_base, byte) : site_base;
      nir_def *guard = shared_guard;
      if (kind == ADJ_OK && variant == 1)
         guard = make_window_guard(&b, bytes, guard_base, enough, span);
      else if (kind == ADJ_PREDICATE && variant == 0 && i)
         guard = nir_iand(&b, shared_guard, nir_ine_imm(&b, lane, i));
      else if (kind == ADJ_PREDICATE && variant == 1)
         guard = nir_iand(&b, shared_guard, i ? nir_ine_imm(&b, lane, i) : extra);
      else if (kind == ADJ_PREDICATE && variant == 3)
         guard = make_window_guard(&b, bytes, off, 4, 4);

      if (kind == ADJ_BRANCH && i)
         nir_push_if(&b, guard);
      nir_def *addr = nir_bcsel(&b, guard, off, nir_imm_int(&b, 0));
      nir_def *desc = nir_bindless_resource_ir3(&b, 32, nir_imm_int(&b, kind == ADJ_SLOT && i ? 0 : 1),
                                               .desc_set = PIANO_DIRECT_STORAGE_SET);
      nir_def *v = nir_load_ssbo(&b, 1, 32, desc, addr, .align_mul = 4,
                                .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER |
                                          (kind == ADJ_VOLATILE ? ACCESS_VOLATILE : 0));
      if (kind == ADJ_BRANCH && i) {
         nir_pop_if(&b, NULL);
         sum = nir_iadd(&b, sum, nir_if_phi(&b, v, nir_imm_int(&b, 0)));
      } else if (kind == ADJ_PREDICATE && variant == 4) {
         sum = nir_iadd(&b, sum, v);
      } else {
         nir_def *res_guard = (kind == ADJ_PREDICATE && variant == 2 && i) ? extra : guard;
         sum = nir_iadd(&b, sum, nir_bcsel(&b, res_guard, v, nir_imm_int(&b, 0)));
      }
   }
   nir_store_shared(&b, sum, nir_imm_int(&b, 0), .align_mul = 4);
   uint8_t prefix[PIANO_DIRECT_BINDINGS] = {0};
   bool joined = join_adjacent_words(b.shader, kind == ADJ_UNCACHED ? 1 : 5, prefix);
   nir_validate_shader(b.shader, "adjacent window");
   if (kind == ADJ_LIMIT_STRADDLE && (variant == 2 || variant == 3)) {
      /* Guard proves only three of the four dwords; the straddling word must
       * stay scalar and never widen into a v4 load. */
      CHECK(joined);
      CHECK(prefix[2] == 3);
      nir_opt_dce(b.shader);
      CHECK(count_ops(&b, nir_intrinsic_load_ssbo) == 2);
      unsigned v3 = 0, v1 = 0;
      nir_foreach_block(block, b.impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic == nir_intrinsic_load_ssbo) {
               CHECK(intr->def.num_components != 4);
               v3 += intr->def.num_components == 3;
               v1 += intr->def.num_components == 1;
            }
         }
      }
      CHECK(v3 == 1 && v1 == 1);
      ralloc_free(b.shader);
      return;
   }
   bool expect = kind <= ADJ_REVERSED;
   CHECK(joined == expect);
   CHECK(prefix[2] == (expect ? n : 0));
   nir_opt_dce(b.shader);
   CHECK(count_ops(&b, nir_intrinsic_load_ssbo) == (expect ? 1 : n));
   if (expect) {
      nir_foreach_block(block, b.impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic == nir_intrinsic_load_ssbo) {
               CHECK(intr->def.num_components == n);
               nir_def *a = intr->src[1].ssa;
               CHECK(tile_operand(a, nir_op_bcsel, 1) == base &&
                     air_literal(tile_operand(a, nir_op_bcsel, 2), 0));
            }
         }
      }
   }
   ralloc_free(b.shader);
}

static void
check_adjacent_bvh_node(unsigned mode)
{
   static const unsigned order_fwd[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
   static const unsigned order_rev[12] = {11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
   static const unsigned order_mix[12] = {1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10};
   const unsigned *order = mode == 1 ? order_rev : mode == 2 ? order_mix : order_fwd;

   nir_builder b = fixture();
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *base = nir_imul_imm(&b, lane, 48);
   nir_def *ubo = nir_imm_int(&b, PIANO_DIRECT_AIR_STORAGE_UBO);
   nir_def *len = nir_load_ubo(&b, 1, 32, ubo, nir_imm_int(&b, 40), .align_mul = 4, .range = 48);
   nir_def *bytes = nir_iand_imm(&b, len, ~3u);
   nir_def *guard = make_window_guard(&b, bytes, base, 48, 48);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *desc = nir_bindless_resource_ir3(&b, 32, nir_imm_int(&b, 1),
                                            .desc_set = PIANO_DIRECT_STORAGE_SET);

   nir_if *branch = mode == 3 ? nir_push_if(&b, guard) : NULL;
   nir_def *sum = zero;
   for (unsigned i = 0; i < 12; ++i) {
      uint32_t byte = order[i] * 4u;
      nir_def *off = byte ? nir_iadd_imm(&b, base, byte) : base;
      nir_def *v;
      if (mode == 3) {
         nir_def *wg = make_window_guard(&b, bytes, off, 4, 4);
         nir_def *addr = nir_bcsel(&b, wg, off, zero);
         nir_def *raw = nir_load_ssbo(&b, 1, 32, desc, addr, .align_mul = 4,
                                      .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
         v = nir_bcsel(&b, wg, raw, zero);
      } else if (mode == 4) {
         nir_def *inner = nir_bcsel(&b, guard, off, zero);
         nir_def *inb = make_window_guard(&b, len, inner, 4, 4);
         nir_def *safe = nir_bcsel(&b, inb, inner, zero);
         nir_def *raw = nir_load_ssbo(&b, 1, 32, desc, safe, .align_mul = 4,
                                      .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
         v = nir_bcsel(&b, guard, nir_bcsel(&b, inb, raw, zero), zero);
      } else {
         nir_def *addr = nir_bcsel(&b, guard, off, zero);
         nir_def *raw = nir_load_ssbo(&b, 1, 32, desc, addr, .align_mul = 4,
                                      .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
         v = nir_bcsel(&b, guard, raw, zero);
      }
      sum = nir_ixor(&b, sum, v);
   }
   if (branch) {
      nir_pop_if(&b, branch);
      sum = nir_if_phi(&b, sum, zero);
   }
   nir_store_shared(&b, sum, zero, .align_mul = 4);

   uint8_t prefix[PIANO_DIRECT_BINDINGS] = {0};
   CHECK(join_adjacent_words(b.shader, 5, prefix));
   CHECK(prefix[2] == 4);
   nir_validate_shader(b.shader, "adjacent bvh node");
   nir_opt_dce(b.shader);
   CHECK(count_ops(&b, nir_intrinsic_load_ssbo) == 3);
   unsigned seen = 0;
   nir_foreach_block(block, b.impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic != nir_intrinsic_load_ssbo)
            continue;
         CHECK(intr->def.num_components == 4);
         nir_def *off = mode == 3 ? intr->src[1].ssa : tile_operand(intr->src[1].ssa, nir_op_bcsel, 1);
         nir_def *got_base = NULL;
         uint32_t got_byte = UINT32_MAX;
         CHECK(air_base_offset(off, &got_base, &got_byte) && got_base == base);
         CHECK(got_byte == 0 || got_byte == 16 || got_byte == 32);
         seen |= 1u << (got_byte / 16);
      }
   }
   CHECK(seen == 7u);
   ralloc_free(b.shader);
}

/* Evaluate the actual replacement with Mesa's constant folder. An extra
 * wide use must survive even when the narrow use becomes a native ALU. */
static void
check_half_rounding(nir_op op, float x, float y, bool quantize, bool narrow, bool expect_half)
{
   nir_builder b = fixture();
   b.fp_math_ctrl = nir_fp_no_fast_math;
   nir_def *a = nir_f2f32(&b, nir_imm_float16(&b, x));
   nir_def *c = narrow ? nir_f2f32(&b, nir_imm_float16(&b, y)) : nir_imm_float(&b, y);
   nir_def *f = nir_build_alu2(&b, op, a, c);
   nir_def *rounded = quantize ? nir_fquantize2f16(&b, f) : nir_f2f32(&b, nir_f2f16_rtne(&b, f));
   nir_store_shared(&b, nir_vec2(&b, f, rounded), nir_imm_int(&b, 0), .align_mul = 4);
   CHECK(nir_shader_alu_pass(b.shader, lower_native_half, nir_metadata_control_flow, NULL) ==
         (quantize || expect_half));
   unsigned count = 0;
   nir_foreach_block(block, b.impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_alu && nir_instr_as_alu(instr)->op == op &&
             nir_instr_as_alu(instr)->def.bit_size == 16)
            count++;
      }
   }
   CHECK(count == expect_half);
   nir_validate_shader(b.shader, "native half rounding");
   while (nir_opt_constant_folding(b.shader)) {}
   nir_intrinsic_instr *store = nir_instr_as_intrinsic(nir_block_last_instr(nir_start_block(b.impl)));
   float exact = op == nir_op_fmul ? x * y : op == nir_op_fadd ? x + y : x - y;
   float result = quantize && fabsf(exact) < 0x1p-14f ? copysignf(0, exact) :
                  _mesa_half_to_float(_mesa_float_to_half(exact));
   for (unsigned i = 0; i < 2; ++i) {
      nir_scalar v = nir_scalar_resolved(store->src[0].ssa, i);
      float expected = i ? result : exact;
      CHECK(nir_scalar_is_const(v));
      CHECK(isnan(expected) ? isnan(nir_scalar_as_float(v)) : nir_scalar_as_uint(v) == fui(expected));
   }
   ralloc_free(b.shader);
}

static void
check_vector_bounds(bool cached, unsigned stride, bool same_offset)
{
   nir_builder b = fixture();
   nir_def *len = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, PIANO_DIRECT_AIR_STORAGE_UBO),
                              nir_imm_int(&b, 40), .align_mul = 4, .range = 48);
   nir_def *offset = nir_load_local_invocation_index(&b);
   nir_def *bytes = nir_iand_imm(&b, len, ~3u);
   nir_def *guard = nir_iand(&b, nir_uge_imm(&b, bytes, 16),
                            nir_uge(&b, nir_iadd_imm(&b, bytes, -16), offset));
   nir_def *masked = nir_bcsel(&b, guard, same_offset ? offset : nir_iadd_imm(&b, offset, 4),
                               nir_imm_int(&b, 0));
   nir_def *test = nir_iand(&b, nir_uge_imm(&b, len, 16),
                           nir_uge(&b, nir_iadd_imm(&b, len, -(int)stride), masked));
   nir_def *outside = nir_uge_imm(&b, nir_iadd_imm(&b, len, -16), 1);
   nir_def *select = nir_bcsel(&b, test, offset, len);
   uint8_t words[PIANO_DIRECT_BINDINGS] = {0};
   struct air_prefix prefix = {cached ? 5u : 1u, words};
   bool match = cached && stride == 16 && same_offset;
   CHECK(nir_shader_alu_pass(b.shader, fold_vector_check, nir_metadata_control_flow, &prefix) == match);
   CHECK(words[2] == (match ? 4 : 0));
   CHECK(nir_shader_alu_pass(b.shader, fold_prefix_size, nir_metadata_control_flow, &prefix) == match);
   CHECK(nir_def_is_const(tile_operand(select, nir_op_bcsel, 0)) == match);
   CHECK(tile_operand(outside, nir_op_uge, 0));
   nir_validate_shader(b.shader, "vector prefix");
   ralloc_free(b.shader);
}

static void
check_first_word(bool cached, bool truncated, unsigned limit, bool inverse)
{
   nir_builder b = fixture();
   nir_def *len = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, PIANO_DIRECT_AIR_STORAGE_UBO),
                              nir_imm_int(&b, 40), .align_mul = 4, .range = 48);
   nir_def *bytes = truncated ? nir_iand_imm(&b, len, ~3u) : len;
   nir_def *test = inverse ? nir_ult_imm(&b, bytes, limit) : nir_uge_imm(&b, bytes, limit);
   nir_def *select = nir_bcsel(&b, test, len, nir_imm_int(&b, 0));
   uint32_t mask = cached ? 5 : 1;
   bool changed = nir_shader_alu_pass(b.shader, fold_first_word, nir_metadata_control_flow, &mask);
   CHECK(changed == (truncated && cached && limit == 4));
   if (changed) {
      nir_def *cond = tile_operand(select, nir_op_bcsel, 0);
      CHECK(nir_def_is_const(cond) && nir_scalar_as_bool(nir_get_scalar(cond, 0)) == !inverse);
   }
   ralloc_free(b.shader);
}

static void
check_middle_word(int step, bool truncate, bool wrap)
{
   nir_builder b = fixture();
   nir_def *center = nir_load_local_invocation_index(&b);
   nir_def *len = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, PIANO_DIRECT_AIR_STORAGE_UBO),
                              nir_imm_int(&b, 8), .align_mul = 4, .range = 16);
   nir_def *bytes = truncate ? nir_iand_imm(&b, len, ~3u) : len;
   nir_def *desc = nir_bindless_resource_ir3(&b, 32, nir_imm_int(&b, 0),
                                            .desc_set = PIANO_DIRECT_STORAGE_SET);
   for (int i = -1; i <= 1; ++i) {
      nir_def *x = i ? nir_iadd_imm(&b, center, i * step) : center;
      if (i && wrap)
         nir_def_as_alu(x)->no_unsigned_wrap = true;
      nir_def *safe = nir_bcsel(&b, nir_ult(&b, x, bytes), x, nir_imm_int(&b, 0));
      nir_def *word = nir_load_ssbo(&b, 1, 32, desc, nir_iand_imm(&b, safe, ~3u), .align_mul = 4,
                                    .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
      nir_store_shared(&b, word, nir_imm_int(&b, 4 * (i + 1)), .align_mul = 4);
   }
   bool joined = reuse_middle_word(b.shader, 1);
   CHECK(joined == (step == 1 && truncate && !wrap));
   nir_opt_dce(b.shader);
   CHECK(count_ops(&b, nir_intrinsic_load_ssbo) == (joined ? 2 : 3));
   ralloc_free(b.shader);
}

enum tap_case { PACKED_BYTE, SCALED_WORD, FIXED_WORD, BAD_FALLBACK, BAD_UNIT, BAD_LENGTH,
                BAD_DESCRIPTOR, BAD_SET, NO_VIEW, RAW_SIZE, BAD_OFFSET, ORDERED_TAP,
                UNALIGNED_TAP, BEFORE_BARRIER, AFTER_STORE, WIDE_TAP };

static void
check_tap(enum tap_case kind)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_if *branch = nir_push_if(&b, nir_ine_imm(&b, x, 0));
   if (kind == BEFORE_BARRIER)
      barrier(&b, nir_var_mem_shared);
   nir_def *ubo = nir_imm_int(&b, PIANO_DIRECT_AIR_STORAGE_UBO + (kind == BAD_UNIT));
   nir_def *len = nir_load_ubo(&b, 1, 32, ubo, nir_imm_int(&b, kind == BAD_LENGTH ? 8 : 40),
                              .align_mul = 4, .range_base = 0, .range = 64);
   nir_def *bytes = kind == RAW_SIZE ? len : nir_iand_imm(&b, len, ~3u);
   nir_def *k = kind == SCALED_WORD ? nir_ishl_imm(&b, x, 2) : x;
   nir_def *guard = nir_ult(&b, k, bytes);
   if (kind == FIXED_WORD) {
      k = nir_imm_int(&b, 16);
      guard = nir_iand(&b, nir_uge_imm(&b, bytes, 4), nir_uge(&b, nir_iadd_imm(&b, bytes, -4), k));
   }
   nir_def *addr = nir_bcsel(&b, guard, kind == BAD_OFFSET ? nir_iadd_imm(&b, k, 4) : k,
                             kind == BAD_FALLBACK ? nir_imm_int(&b, 4) : zero);
   if (kind != SCALED_WORD && kind != FIXED_WORD && kind != UNALIGNED_TAP)
      addr = nir_iand_imm(&b, addr, ~3u);
   nir_def *desc = nir_bindless_resource_ir3(&b, 32, nir_imm_int(&b, kind == BAD_DESCRIPTOR ? 0 : 1),
                                            .desc_set = PIANO_DIRECT_STORAGE_SET + (kind == BAD_SET));
   uint32_t cached = kind == NO_VIEW ? 1 : 5;
   nir_def *v = NULL;
   for (unsigned i = 0; i < 2; ++i) {
      v = nir_load_ssbo(&b, kind == WIDE_TAP ? 2 : 1, 32, desc, addr, .align_mul = 4,
                        .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER |
                                  (kind == ORDERED_TAP ? ACCESS_VOLATILE : 0));
   }
   if (kind == AFTER_STORE)
      nir_store_shared(&b, x, zero, .align_mul = 4);
   nir_pop_if(&b, branch);
   CHECK(lift_air_taps(b.shader, cached) == (kind <= FIXED_WORD));
   CHECK((nir_def_block(v) == nir_start_block(b.impl)) == (kind <= FIXED_WORD));
   ralloc_free(b.shader);
}

enum component_case { REUSE, OTHER_GUARD, OTHER_SLOT, OTHER_OFFSET, OTHER_WIDTH,
                      OTHER_CHANNEL, OTHER_ZERO, OTHER_ACCESS, NONDOMINATING };

static void
check_component(enum component_case kind)
{
   nir_builder b = fixture();
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *guard = nir_ine_imm(&b, lane, 0);
   nir_def *other = nir_ine_imm(&b, lane, 1);
   nir_def *out[2];
   for (unsigned i = 0; i < 2; ++i) {
      nir_if *outer = !i && kind == NONDOMINATING ? nir_push_if(&b, other) : NULL;
      nir_def *fallback = nir_imm_int(&b, i && kind == OTHER_ZERO);
      nir_if *branch = nir_push_if(&b, i && kind == OTHER_GUARD ? other : guard);
      nir_def *slot = nir_imm_int(&b, i && kind == OTHER_SLOT);
      nir_def *desc = nir_bindless_resource_ir3(&b, 32, slot, .desc_set = PIANO_DIRECT_STORAGE_SET);
      nir_def *offset = nir_imm_int(&b, i && kind == OTHER_OFFSET ? 4 : 0);
      nir_def *vec = nir_load_ssbo(&b, i && kind == OTHER_WIDTH ? 3 : 4, 32, desc, offset,
                                  .align_mul = 4, .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER |
                                  (i && kind == OTHER_ACCESS ? ACCESS_VOLATILE : 0));
      nir_def *c = nir_channel(&b, vec, i && kind == OTHER_CHANNEL ? 2 : 1);
      nir_pop_if(&b, branch);
      out[i] = nir_if_phi(&b, c, fallback);
      nir_store_shared(&b, out[i], nir_ishl_imm(&b, lane, 2), .align_mul = 4);
      if (outer)
         nir_pop_if(&b, outer);
   }
   CHECK(reuse_air_components(b.shader) == (kind == REUSE));
   CHECK(nir_def_is_unused(out[1]) == (kind == REUSE));
   ralloc_free(b.shader);
}

enum parameter_case { SAME_WORD, NO_CACHE, DIFFERENT_SLOT, DIFFERENT_WORD, OTHER_MASK,
                      VOLATILE_READ, EXTRA_USE, INSUFFICIENT, SHIFTED, VARIABLE_WORD };

static void
check_parameter(enum parameter_case kind, unsigned n)
{
   nir_builder b = fixture();
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *cond = nir_ine_imm(&b, lane, 0);
   nir_if *branch = nir_push_if(&b, cond);
   for (unsigned i = 0; i < 2; ++i) {
      if (i)
         nir_push_else(&b, branch);
      unsigned slot = i && kind == DIFFERENT_SLOT ? 2 : 1;
      unsigned index = i && kind == DIFFERENT_WORD ? 8 : 4;
      unsigned width = i && kind == INSUFFICIENT ? 4 : n * 4;
      nir_def *record = nir_imm_ivec2(&b, slot, 0);
      nir_def *len = nir_usub_sat(&b, nir_get_ssbo_size(&b, 32, record), nir_imm_int(&b, 0));
      nir_def *bytes = nir_ishl_imm(&b, nir_ushr_imm(&b, len, 2), 2);
      nir_def *guard = nir_iand(&b, nir_uge_imm(&b, bytes, width),
                                nir_uge_imm(&b, nir_iadd_imm(&b, bytes, -(int)width), index * 4));
      nir_def *word = nir_bcsel(&b, guard, i && kind == VARIABLE_WORD ? lane : nir_imm_int(&b, index),
                                nir_imm_int(&b, 0));
      nir_def *v = nir_load_ssbo(&b, n, 32, record, word, .align_mul = 4,
                                 .offset_shift = i && kind == SHIFTED ? 0 : 2,
                                 .access = i && kind == VOLATILE_READ ? ACCESS_VOLATILE : 0);
      if (i && kind == EXTRA_USE)
         nir_iadd(&b, v, v);
      nir_def *result = nir_bcsel(&b, i && kind == OTHER_MASK ? cond : guard, v, nir_imm_zero(&b, n, 32));
      nir_store_shared(&b, result, nir_ishl_imm(&b, lane, 4), .align_mul = 4);
   }
   nir_pop_if(&b, branch);
   struct air_parameters params = { .cached = kind == NO_CACHE ? 0 : 6 };
   bool share = kind == SAME_WORD && n > 1;
   CHECK(nir_shader_intrinsics_pass(b.shader, share_air_parameters, nir_metadata_control_flow, &params) == share);
   nir_opt_dce(b.shader);
   CHECK(count_ops(&b, nir_intrinsic_load_ssbo) == (share ? 1 : 2));
   if (share) {
      nir_intrinsic_instr *load = nir_def_as_intrinsic(params.reads[0].common);
      CHECK(load->instr.block == nir_start_block(b.impl) && load->def.num_components == n);
      CHECK(air_literal(load->src[1].ssa, 4) && nir_intrinsic_offset_shift(load) == 2);
   }
   ralloc_free(b.shader);
}

enum read_case { FULL, PAIR, SINGLE, FOLDED, WRONG_SLOT, SHORT, GAP, EXTRA, ORDERED,
                 UNMASKED, WRONG_OFFSET, NO_READ, WEAK_ALIGNMENT, TRIPLE, FOLDED_PAIR,
                 FOLDED_TRIPLE, FOLDED_QUAD, BAD_TRUE, BAD_FALSE, BAD_GUARD, INTERVENING };

static void
check_read(enum read_case kind)
{
   nir_builder b = fixture();
   unsigned n = kind == SINGLE || kind == FOLDED ? 1 : kind == PAIR ? 2 : 4;
   bool folded = kind == FOLDED || (kind >= FOLDED_PAIR && kind <= BAD_GUARD);
   if (kind == TRIPLE || kind == FOLDED_TRIPLE)
      n = 3;
   if (kind == FOLDED_PAIR)
      n = 2;
   bool join = kind == FULL || kind == PAIR || (kind >= TRIPLE && kind <= FOLDED_QUAD);
   unsigned width = kind == SHORT ? 4 : n * 4;
   nir_def *record = nir_imm_ivec2(&b, 1, 0);
   nir_def *query = kind == WRONG_SLOT ? nir_imm_ivec2(&b, 2, 0) : record;
   nir_def *len = nir_usub_sat(&b, nir_get_ssbo_size(&b, 32, query), nir_imm_int(&b, 0));
   nir_def *bytes = nir_ishl_imm(&b, nir_ushr_imm(&b, len, 2), 2);
   nir_def *raw = folded ? nir_imm_int(&b, 12) : nir_load_local_invocation_index(&b);
   nir_def *guard = nir_iand(&b, nir_uge_imm(&b, bytes, width),
                             nir_uge(&b, nir_iadd_imm(&b, bytes, -(int)width), raw));
   nir_def *zero = nir_imm_int(&b, 0);
   if (kind == WRONG_OFFSET)
      raw = nir_iadd_imm(&b, raw, 4);
   nir_def *word = folded ? nir_bcsel(&b, guard, nir_imm_int(&b, 3), zero)
                                  : nir_ushr_imm(&b, nir_bcsel(&b, guard, raw, zero), 2);
   CHECK(air_checked_word(word, 1) == (n == 1 || kind == SHORT));
   CHECK(!air_checked_word(word, 2));
   nir_def *words[4];
   for (unsigned i = 0; i < n; ++i) {
      if (kind == INTERVENING && i == 2)
         barrier(&b, nir_var_mem_ssbo);
      nir_def *idx = i ? nir_iadd_imm(&b, word, i + (kind == GAP)) : word;
      if (folded && i)
         idx = nir_bcsel(&b, kind == BAD_GUARD ? nir_inot(&b, guard) : guard,
                         nir_imm_int(&b, 3 + i + (kind == BAD_TRUE)),
                         nir_imm_int(&b, i + (kind == BAD_FALSE)));
      words[i] = nir_load_ssbo(&b, 1, 32, record, idx, .align_mul = kind == WEAK_ALIGNMENT ? 2 : 4,
                               .offset_shift = 2,
                               .access = kind == ORDERED ? ACCESS_VOLATILE : 0);
   }
   nir_def *vec = nir_vec(&b, words, n);
   if (kind == EXTRA)
      nir_iadd_imm(&b, words[1], 3);
   nir_def *masked = kind == UNMASKED ? vec : nir_bcsel(&b, guard, vec, nir_imm_zero(&b, n, 32));
   nir_store_shared(&b, masked, zero, .align_mul = 4);
   uint32_t reads = kind == NO_READ ? 0 : 2;
   CHECK(nir_shader_alu_pass(b.shader, join_air_reads, nir_metadata_control_flow, &reads) == join);
   nir_opt_dce(b.shader);
   if (join) {
      CHECK(count_ops(&b, nir_intrinsic_load_ssbo) == 1);
      nir_def *result = nir_def_as_alu(masked)->src[1].src.ssa;
      CHECK(nir_def_is_intrinsic(result) && result->num_components == n);
      nir_intrinsic_instr *load = nir_def_as_intrinsic(result);
      CHECK(load->src[0].ssa == record && load->src[1].ssa == word);
      CHECK(nir_intrinsic_offset_shift(load) == 2 && nir_intrinsic_align_mul(load) == 4);
   }
   ralloc_free(b.shader);
}

static nir_def *
test_ubo(nir_builder *b, unsigned slot, unsigned byte, unsigned n)
{
   return nir_load_ubo(b, n, 32, nir_imm_int(b, slot), nir_imm_int(b, byte),
                       .align_mul = 4, .range_base = byte, .range = 4 * n);
}

enum copy_case {
   COPY_RECT, COPY_ALIAS, COPY_SWAP, COPY_SHORT, COPY_SIZE, COPY_LANE, COPY_SIDE, COPY_BASE
};

static void
check_copy(enum copy_case kind, unsigned width, unsigned height, bool expect_wide)
{
   nir_builder b = fixture();
   b.shader->info.shared_size = 0;
   b.shader->info.workgroup_size[0] = width;
   b.shader->info.workgroup_size[1] = height;
   nir_def *id = nir_load_local_invocation_id(&b);
   nir_def *group = nir_load_workgroup_id(&b);
   nir_def *x = nir_iadd(&b, nir_ishl_imm(&b, nir_channel(&b, group, 0), util_logbase2(width)),
                         nir_channel(&b, id, 0));
   nir_def *y = nir_iadd(&b, nir_ishl_imm(&b, nir_channel(&b, group, 1), util_logbase2(height)),
                         nir_channel(&b, id, 1));
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *cols = kind == COPY_LANE ? y : nir_imm_int(&b, 16);
   nir_push_if(&b, nir_iand(&b, nir_ult_imm(&b, y, 13), nir_ult(&b, x, cols)));
   nir_def *dx = nir_imm_int(&b, 1), *dy = nir_imm_int(&b, 20);
   nir_def *index = nir_iadd(&b, nir_imul(&b, dy, y), nir_imul(&b, dx, x));
   nir_def *off = nir_ishl_imm(&b, index, 2);
   nir_def *size = test_ubo(&b, PIANO_DIRECT_AIR_STORAGE_UBO, kind == COPY_SIZE ? 24 : 8, 1);
   nir_def *valid = nir_ult(&b, off, nir_iand_imm(&b, size, ~3u));
   nir_def *desc = nir_bindless_resource_ir3(&b, 32, zero, .desc_set = PIANO_DIRECT_STORAGE_SET);
   nir_def *read = nir_load_ssbo(&b, 1, 32, desc, nir_bcsel(&b, valid, off, zero),
                                 .align_mul = 4, .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
   nir_def *value = nir_bcsel(&b, valid, read, zero);
   unsigned byte = (PIANO_ROOT_FIRST_SLOT + 1) * PIANO_ROOT_ENTRY_BYTES;
   nir_def *words = test_ubo(&b, PIANO_DIRECT_AIR_ROOT_UBO, byte + (kind == COPY_BASE ? 8 : 0), 2);
   nir_def *addr = nir_pack_64_2x32_split(&b, nir_channel(&b, words, 0), nir_channel(&b, words, 1));
   nir_def *length = test_ubo(&b, PIANO_DIRECT_AIR_ROOT_UBO, byte + 16, 1);
   nir_def *last = nir_iadd_imm(&b, length, kind == COPY_SHORT ? -3 : -4);
   nir_def *fits = nir_iand(&b, nir_uge_imm(&b, length, 4), nir_uge(&b, last, off));
   nir_def *ptr = nir_iadd(&b, addr, nir_u2u64(&b, nir_iand_imm(&b, off, ~3u)));
   nir_def *dst = nir_bcsel(&b, fits, ptr, nir_imm_int64(&b, 0));
   nir_store_global_offset(&b, value, dst, zero, .align_mul = 4);
   if (kind == COPY_SIDE)
      nir_store_global_offset(&b, x, dst, zero, .align_mul = 4);
   nir_pop_if(&b, NULL);
   nir_opt_copy_prop(b.shader);
   CHECK(vector_copy(b.shader, kind == COPY_ALIAS ? 0 : 1, kind == COPY_SWAP ? 4 : 2, 64) ==
         expect_wide);
   nir_validate_shader(b.shader, "guarded copy");
   unsigned wide = 0, scalar = 0;
   nir_foreach_block(block, b.impl) {
      nir_foreach_instr(i, block) {
         if (i->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(i);
         if (intr->intrinsic == nir_intrinsic_load_ssbo || intr->intrinsic == nir_intrinsic_store_global ||
             intr->intrinsic == nir_intrinsic_store_global_offset) {
            if (intr->num_components == 4 && nir_intrinsic_align_mul(intr) == 16)
               wide++;
            if (intr->num_components == 1)
               scalar++;
         }
      }
   }
   CHECK(wide == (expect_wide ? 2 : 0) && scalar == (kind == COPY_SIDE ? 3 : 2));
   ralloc_free(b.shader);
}

static void
check_global(unsigned delta, bool ordered)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *addr = nir_iadd_imm(&b, nir_u2u64(&b, x), delta);
   nir_store_global_offset(&b, x, addr, nir_imm_int(&b, 0), .align_mul = 4,
                           .access = ordered ? ACCESS_VOLATILE : 0);
   CHECK(nir_shader_intrinsics_pass(b.shader, air_global_offset, nir_metadata_control_flow, NULL) ==
         (!ordered && (delta == 4 || delta == 8 || delta == 12)));
   nir_validate_shader(b.shader, "global displacement");
   ralloc_free(b.shader);
}

/* The high half of a word stored into the high half of another, whose two shifts folded into a mask. Bits
 * that leave the field, or that the word keeps, are not the field's. */
static void
check_high_half(uint32_t kept, uint32_t stored, bool folds)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *at = nir_ishl_imm(&b, nir_channel(&b, nir_load_local_invocation_id(&b), 0), 2);
   nir_def *bits = nir_iand_imm(&b, x, stored);
   nir_shared_atomic(&b, 32, at, nir_ior_imm(&b, bits, kept), .atomic_op = nir_atomic_op_iand);
   nir_shared_atomic(&b, 32, at, bits, .atomic_op = nir_atomic_op_ior);
   struct hash_table *ranges = _mesa_pointer_hash_table_create(NULL);
   CHECK(nir_shader_intrinsics_pass(b.shader, store_tile_field, nir_metadata_control_flow, ranges) == folds);
   ralloc_free(ranges);
   nir_validate_shader(b.shader, "high half");
   nir_opt_constant_folding(b.shader);
   unsigned atomics = 0, stores = 0;
   nir_foreach_block(block, b.impl)
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         atomics += intr->intrinsic == nir_intrinsic_shared_atomic;
         if (intr->intrinsic != nir_intrinsic_store_shared)
            continue;
         stores++;
         nir_def *half = tile_operand(intr->src[0].ssa, nir_op_u2u16, 0);
         uint32_t by;
         CHECK(tile_operand(half, nir_op_ushr, 0) == (stored == ~kept ? x : bits) && tile_literal(tile_operand(half, nir_op_ushr, 1), &by) && by == 16);
         CHECK(tile_operand(intr->src[1].ssa, nir_op_iadd, 0) == at &&
               tile_literal(tile_operand(intr->src[1].ssa, nir_op_iadd, 1), &by) && by == 2);
      }
   CHECK(stores == folds && atomics == (folds ? 0 : 2));
   ralloc_free(b.shader);
}

static void
check_saturation(bool saturated, uint32_t bits)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *v = saturated ? nir_fsat(&b, x) : x;
   nir_def *cond = nir_ieq_imm(&b, v, bits);
   nir_if *branch = nir_push_if(&b, cond);
   nir_def *read = nir_load_ssbo(&b, 1, 32, nir_imm_int(&b, 0), x, .align_mul = 4,
                                 .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
   nir_store_global_offset(&b, read, nir_u2u64(&b, x), x, .align_mul = 4);
   nir_pop_if(&b, branch);
   bool match = saturated && bits == 0x7f800000;
   CHECK(nir_shader_alu_pass(b.shader, fold_saturated_inf, nir_metadata_control_flow, NULL) == match);
   if (match)
      CHECK(nir_src_is_const(branch->condition) && !nir_src_as_bool(branch->condition));
   share_air_arithmetic(b.shader);
   CHECK(nir_def_block(read) == nir_if_first_then_block(branch));
   CHECK(nir_intrinsic_access(nir_def_as_intrinsic(read)) == (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER));
   nir_validate_shader(b.shader, "saturated infinity");
   ralloc_free(b.shader);
}

static void
check_narrow(unsigned high, unsigned width, unsigned shift)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *len = nir_pack_64_2x32_split(&b, x, nir_imm_int(&b, high));
   nir_def *off = nir_iadd(&b, x, nir_ishl_imm(&b, x, shift));
   nir_def *last = nir_iadd_imm(&b, len, -(int)width);
   nir_def *guard = nir_iand(&b, nir_uge_imm(&b, x, 4), nir_uge(&b, last, nir_u2u64(&b, off)));
   nir_def *mask = nir_pack_64_2x32_split(&b, nir_iand_imm(&b, x, 3), nir_imm_int(&b, high));
   nir_def *delta = nir_iadd(&b, nir_u2u64(&b, off), nir_ineg(&b, mask));
   nir_store_global_offset(&b, x, nir_bcsel(&b, guard, delta, len), x, .align_mul = 4);
   CHECK(nir_shader_alu_pass(b.shader, narrow_span, nir_metadata_control_flow, NULL) ==
         (!high && width == 4));
   CHECK(nir_shader_alu_pass(b.shader, fold_masked_subtract, nir_metadata_control_flow, NULL) ==
         (!high && shift >= 2));
   nir_validate_shader(b.shader, "low word proofs");
   ralloc_free(b.shader);
}

static void
check_span(unsigned width, uint32_t k, bool dynamic, bool mismatch)
{
   nir_builder b = fixture();
   nir_def *record = nir_imm_ivec2(&b, 1, 0);
   nir_def *len = nir_usub_sat(&b, nir_get_ssbo_size(&b, 32, record), nir_imm_int(&b, 0));
   nir_def *bytes = nir_ishl_imm(&b, nir_ushr_imm(&b, len, 2), 2);
   nir_def *raw = dynamic ? nir_load_local_invocation_index(&b) : nir_imm_int(&b, k);
   nir_def *enough = width == 1 ? nir_ine_imm(&b, bytes, 0) : nir_uge_imm(&b, bytes, width);
   nir_def *last = nir_iadd_imm(&b, bytes, -(int)width - mismatch);
   nir_def *guard = nir_iand(&b, enough, nir_uge(&b, last, raw));
   nir_def *safe = nir_bcsel(&b, guard, raw, nir_imm_int(&b, 0));
   nir_def *word = nir_ushr_imm(&b, safe, 2);
   CHECK(air_checked_word(word, 1) == (!mismatch && (width == 1 || width == 2 || width == 4)));
   CHECK(!air_checked_word(word, 0));
   nir_def *loaded = nir_load_ssbo(&b, 1, 32, record, word, .align_mul = 4, .offset_shift = 2);
   nir_def *result = nir_bcsel(&b, guard, loaded, nir_imm_int(&b, 0));
   struct piano_direct_intervals proof = {0};
   uint8_t ref = inline_checked_word(&proof, nir_get_scalar(result, 0));
   bool exact = !dynamic && !mismatch && width == 4 && !(k % 4) && k <= INT32_MAX;
   CHECK((ref != UINT8_MAX) == exact);
   if (exact) {
      CHECK(proof.terms[ref - 1].op == PIANO_INLINE_WORD && proof.terms[ref - 1].aux == 1);
      CHECK(proof.terms[proof.terms[ref - 1].a - 1].value == k);
      nir_def *wrong = nir_load_ssbo(&b, 1, 32, nir_imm_ivec2(&b, 0, 0), word,
                                      .align_mul = 4, .offset_shift = 2);
      nir_def *other = nir_bcsel(&b, guard, wrong, nir_imm_int(&b, 0));
      CHECK(inline_checked_word(&proof, nir_get_scalar(other, 0)) == UINT8_MAX);
   }
   CHECK(nir_shader_alu_pass(b.shader, fold_air_span, nir_metadata_control_flow, NULL) ==
         (!mismatch && (!dynamic || width == 1)));
   nir_def *test = tile_operand(safe, nir_op_bcsel, 0);
   if (mismatch || (dynamic && width != 1)) {
      CHECK(test == guard);
   } else if (dynamic) {
      CHECK(tile_operand(test, nir_op_ult, 0) == raw && tile_operand(test, nir_op_ult, 1) == bytes);
   } else if (k > UINT32_MAX - width) {
      CHECK(nir_def_is_const(test) && !nir_scalar_as_bool(nir_get_scalar(test, 0)));
   } else {
      CHECK(tile_operand(test, nir_op_uge, 0) == bytes);
      CHECK(air_literal(tile_operand(test, nir_op_uge, 1), k + width));
   }
   ralloc_free(b.shader);
}

static void
check_alignment(unsigned width, unsigned s, unsigned t)
{
   nir_builder b = fixture();
   nir_def *lane = nir_load_local_invocation_index(&b);
   nir_def *offset = nir_iadd(&b, nir_imm_int(&b, 0), nir_ishl_imm(&b, lane, s));
   nir_def *bytes = nir_ishl_imm(&b, lane, t);
   nir_def *guard = nir_iand(&b, nir_uge_imm(&b, bytes, width),
                             nir_uge(&b, nir_iadd_imm(&b, bytes, -(int)width), offset));
   nir_def *use = nir_bcsel(&b, guard, lane, bytes);
   bool expect = (width == 2 || width == 4) && (1u << s) >= width && (1u << t) >= width;
   CHECK(nir_shader_alu_pass(b.shader, fold_air_span, nir_metadata_control_flow, NULL) == expect);
   nir_def *test = tile_operand(use, nir_op_bcsel, 0);
   if (expect)
      CHECK(tile_operand(test, nir_op_ult, 0) == offset && tile_operand(test, nir_op_ult, 1) == bytes);
   else
      CHECK(test == guard);
   ralloc_free(b.shader);
}

static void
check_modular(unsigned a, unsigned c, unsigned mask, bool match)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *high = nir_iand_imm(&b, nir_ishl_imm(&b, x, a), 65535);
   nir_def *sum = nir_iand_imm(&b, nir_iadd(&b, high, x), mask);
   nir_def *result = nir_iand_imm(&b, nir_ishl_imm(&b, sum, c), 65535);
   nir_def *use = nir_iadd_imm(&b, result, 7);
   CHECK(nir_shader_alu_pass(b.shader, lower_ushort_address, nir_metadata_control_flow, NULL) == match);
   if (match) {
      nir_def *ext = tile_operand(use, nir_op_iadd, 0);
      nir_def *shift = tile_operand(ext, nir_op_u2u32, 0);
      CHECK(shift && shift->bit_size == 16 && tile_operand(shift, nir_op_ishl, 0));
   }
   ralloc_free(b.shader);
}

enum tap_pair { SAME_TAP_PAIR, DIFFERENT_DY, DIFFERENT_CENTER, WRAP_FLAG, SIBLING, UNCACHED_PAIR };

static void
check_tap_pair(enum tap_pair kind)
{
   nir_builder b = fixture();
   nir_def *center = nir_load_local_invocation_index(&b);
   nir_def *dx = nir_imm_int(&b, -1), *dy = nir_imm_int(&b, 8);
   nir_def *desc = nir_bindless_resource_ir3(&b, 32, nir_imm_int(&b, 0),
                                            .desc_set = PIANO_DIRECT_STORAGE_SET);
   nir_def *len = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, PIANO_DIRECT_AIR_STORAGE_UBO),
                              nir_imm_int(&b, 8), .align_mul = 4, .range = 16);
   nir_def *bytes = nir_iand_imm(&b, len, ~3u);
   nir_def *cond = nir_ine_imm(&b, center, 0);
   nir_if *branch = kind == SIBLING ? nir_push_if(&b, cond) : NULL;
   nir_def *index[2];
   for (unsigned i = 0; i < 2; ++i) {
      if (i && branch)
         nir_push_else(&b, branch);
      else if (i)
         branch = nir_push_if(&b, cond);
      nir_def *x = i && kind == DIFFERENT_CENTER ? dx : center;
      nir_def *first = nir_iadd(&b, x, i ? dy : dx);
      if (!i && kind == WRAP_FLAG)
         nir_def_as_alu(first)->no_unsigned_wrap = true;
      index[i] = nir_iadd(&b, first, i || kind == DIFFERENT_DY ? dx : dy);
      nir_def *safe = nir_bcsel(&b, nir_ult(&b, index[i], bytes), index[i], nir_imm_int(&b, 0));
      nir_load_ssbo(&b, 1, 32, desc, nir_iand_imm(&b, safe, ~3u), .align_mul = 4,
                    .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
   }
   nir_pop_if(&b, branch);
   CHECK(reuse_packed_taps(b.shader, kind == UNCACHED_PAIR ? 0 : 1) == (kind == SAME_TAP_PAIR));
   CHECK(nir_def_is_unused(index[1]) == (kind == SAME_TAP_PAIR));
   ralloc_free(b.shader);
}

enum early_case { EARLY, MISSING_PARAM, BAD_PARAM, WIDE_PARAM, ORDERED_PARAM,
                  EARLY_STORE, EARLY_JOIN, WRAPPING, BAD_TAP, EARLY_NO_VIEW };

static void
check_early(enum early_case kind)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_if *branch = nir_push_if(&b, nir_ine_imm(&b, x, 0));
   nir_def *desc = nir_bindless_resource_ir3(&b, 32, zero, .desc_set = PIANO_DIRECT_STORAGE_SET);
   if (kind != MISSING_PARAM) {
      nir_load_ssbo(&b, kind == WIDE_PARAM ? 2 : 1, 32, desc,
                    kind == BAD_PARAM ? nir_imm_int(&b, 4) : zero, .align_mul = 4,
                    .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER |
                              (kind == ORDERED_PARAM ? ACCESS_VOLATILE : 0));
   }
   if (kind == EARLY_STORE)
      nir_store_shared(&b, x, zero, .align_mul = 4);
   if (kind == EARLY_JOIN)
      barrier(&b, nir_var_mem_shared);
   nir_def *len = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, PIANO_DIRECT_AIR_STORAGE_UBO),
                              nir_imm_int(&b, 8), .align_mul = 4, .range = 16);
   nir_def *bytes = nir_iand_imm(&b, len, ~3u);
   nir_def *k = nir_ishl_imm(&b, x, 2);
   if (kind == WRAPPING)
      nir_def_as_alu(k)->no_signed_wrap = true;
   nir_def *addr = nir_bcsel(&b, nir_ult(&b, k, bytes), k, kind == BAD_TAP ? x : zero);
   nir_def *v = nir_load_ssbo(&b, 1, 32, desc, addr, .align_mul = 4,
                              .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
   nir_if *inner = nir_push_if(&b, nir_ine_imm(&b, v, 0));
   nir_pop_if(&b, inner);
   nir_pop_if(&b, branch);
   CHECK(early_packed_word(b.shader, kind == EARLY_NO_VIEW ? 0 : 1) == (kind == EARLY));
   CHECK((nir_def_block(v) == nir_start_block(b.impl)) == (kind == EARLY));
   ralloc_free(b.shader);
}

enum branch_tap_case {
   TAP_TABLE, TAP_PAIR, TAP_PACKED, TAP_OTHER_ARM, TAP_OTHER_SIZE, TAP_MISSING_VIEW,
   TAP_BAD_OFFSET, TAP_WRAP, TAP_ORDERED, TAP_BARRIER, TAP_PHI, TAP_SMALL
};

static void
check_branch_tap(enum branch_tap_case kind)
{
   nir_builder b = fixture();
   bool pair = kind == TAP_PAIR || kind == TAP_OTHER_ARM;
   bool packed = kind == TAP_PACKED;
   b.shader->info.uses_control_barrier = packed;
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *desc = nir_bindless_resource_ir3(&b, 32, zero, .desc_set = PIANO_DIRECT_STORAGE_SET);
   nir_def *stride = nir_bindless_resource_ir3(&b, 32, nir_imm_int(&b, 1),
                                               .desc_set = PIANO_DIRECT_STORAGE_SET);
   unsigned access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER;
   nir_if *clip = nir_push_if(&b, nir_ult_imm(&b, x, 32));
   if (!pair && !packed && kind != TAP_SMALL)
      nir_load_ssbo(&b, 4, 32, stride, zero, .align_mul = 4, .access = access);
   if (kind == TAP_BARRIER)
      barrier(&b, nir_var_mem_global);
   nir_def *input = x;
   if (kind == TAP_PHI) {
      nir_push_if(&b, nir_ine_imm(&b, x, 1));
      nir_pop_if(&b, NULL);
      input = nir_if_phi(&b, x, zero);
   }
   nir_if *inner = nir_push_if(&b, nir_ine_imm(&b, x, 0));
   nir_def *word[2];
   for (unsigned j = 0; j < (pair ? 2 : 1); ++j) {
      if (j)
         nir_push_else(&b, inner);
      nir_def *pitch = nir_load_ssbo(&b, 1, 32, stride, zero, .align_mul = 4,
                                     .access = access | (kind == TAP_ORDERED ? ACCESS_VOLATILE : 0));
      nir_def *offset = nir_imul(&b, input, pitch);
      if (kind == TAP_WRAP)
         nir_def_as_alu(offset)->no_unsigned_wrap = true;
      if (j && kind == TAP_OTHER_ARM)
         offset = nir_iadd_imm(&b, offset, 1);
      if (!packed)
         offset = nir_ishl_imm(&b, offset, 2);
      nir_def *len = test_ubo(&b, PIANO_DIRECT_AIR_STORAGE_UBO, kind == TAP_OTHER_SIZE ? 24 : 8, 1);
      nir_def *valid = nir_ult(&b, offset, nir_iand_imm(&b, len, ~3u));
      nir_def *addr = nir_bcsel(&b, valid, offset, kind == TAP_BAD_OFFSET ? x : zero);
      if (packed)
         addr = nir_iand_imm(&b, addr, ~3u);
      word[j] = nir_load_ssbo(&b, 1, 32, desc, addr, .align_mul = 4, .access = access);
      nir_store_shared(&b, nir_bcsel(&b, valid, word[j], zero), zero, .align_mul = 4);
   }
   nir_pop_if(&b, inner);
   nir_pop_if(&b, clip);
   bool move = kind == TAP_TABLE || kind == TAP_PAIR || packed;
   nir_validate_shader(b.shader, "before early tap");
   CHECK(early_branch_tap(b.shader, kind == TAP_MISSING_VIEW ? 1 : 3) == move);
   for (unsigned j = 0; j < (pair ? 2 : 1); ++j)
      CHECK((nir_def_block(word[j]) == nir_start_block(b.impl)) == move);
   nir_opt_cse(b.shader);
   if (pair)
      CHECK(count_ops(&b, nir_intrinsic_load_ssbo) == (move ? 2 : 4));
   nir_validate_shader(b.shader, "after early tap");
   ralloc_free(b.shader);
}

static void
check_subtract(unsigned mask, bool wrong_x, bool high_word)
{
   nir_builder b = fixture();
   nir_def *x = nir_u2u64(&b, nir_load_local_invocation_index(&b));
   nir_def *lo = nir_unpack_64_2x32_split_x(&b, wrong_x ? nir_iadd_imm(&b, x, 1) : x);
   nir_def *pack = nir_pack_64_2x32_split(&b, nir_iand(&b, lo, nir_imm_int(&b, mask)),
                                          nir_imm_int(&b, high_word));
   nir_def *addr = nir_iadd(&b, x, nir_ineg(&b, pack));
   nir_def *use = nir_u2u32(&b, addr);
   bool ok = !wrong_x && !high_word;
   CHECK(nir_shader_alu_pass(b.shader, fold_masked_subtract, nir_metadata_control_flow, NULL) == ok);
   if (ok) {
      nir_def *v = tile_operand(use, nir_op_u2u32, 0);
      CHECK(tile_operand(v, nir_op_iand, 0) == x);
      CHECK(nir_scalar_as_uint(nir_get_scalar(tile_operand(v, nir_op_iand, 1), 0)) == ~(uint64_t)mask);
   }
   ralloc_free(b.shader);
}

static void
check_clamp(uint32_t hi, uint32_t extra, bool lower, bool same, bool expect)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *bounded = lower ? nir_fmax(&b, x, nir_imm_float(&b, 0)) : x;
   nir_def *a = nir_fmin(&b, bounded, nir_imm_int(&b, hi));
   nir_def *v = nir_f2u32(&b, nir_fmin(&b, a, nir_imm_int(&b, extra)));
   nir_def *mag = nir_iand_imm(&b, same ? a : x, 0x7fffffff);
   nir_def *nan = nir_ult(&b, nir_imm_int(&b, 0x7f800000), mag);
   nir_def *result = nir_bcsel(&b, nan, nir_imm_int(&b, 0), v);
   nir_def *use = nir_ine_imm(&b, result, 0);
   CHECK(nir_shader_alu_pass(b.shader, fold_clamped_uint, nir_metadata_control_flow, NULL) == expect);
   if (expect)
      CHECK(tile_operand(tile_operand(use, nir_op_ine, 0), nir_op_f2u32, 0) == a);
   ralloc_free(b.shader);
}

static void
check_tap_offsets(bool sub, bool mixed, unsigned channel)
{
   nir_builder b = fixture();
   nir_def *id = nir_load_local_invocation_id(&b);
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *y = nir_channel(&b, id, channel);
   nir_def *stride = nir_imm_int(&b, -257);
   nir_variable *a = nir_local_variable_create(b.impl, glsl_uint_type(), "a");
   nir_variable *c = nir_local_variable_create(b.impl, glsl_uint_type(), "c");
   nir_def *dx = nir_load_var(&b, a), *dy = nir_load_var(&b, c);
   nir_def *xs = sub ? nir_iadd(&b, x, nir_ineg(&b, dx)) : nir_iadd(&b, dx, x);
   nir_def *ys = (sub != mixed) ? nir_iadd(&b, y, nir_ineg(&b, dy)) : nir_iadd(&b, dy, y);
   nir_def *addr = nir_iadd(&b, xs, nir_imul(&b, ys, stride));
   nir_def *use = nir_ine_imm(&b, addr, 0);
   nir_opt_copy_prop(b.shader);
   CHECK(nir_shader_alu_pass(b.shader, factor_tap_offsets, nir_metadata_control_flow, NULL) == !mixed);
   if (!mixed) {
      nir_def *result = tile_operand(use, nir_op_ine, 0);
      nir_def *center = tile_operand(result, nir_op_iadd, 0);
      nir_def *delta = tile_operand(result, nir_op_iadd, 1);
      if (sub)
         delta = tile_operand(delta, nir_op_ineg, 0);
      CHECK(tile_operand(delta, nir_op_iadd, 0) == dx);
      CHECK(tile_operand(tile_operand(delta, nir_op_iadd, 1), nir_op_imul, 0) == dy);
      nir_def *row = tile_operand(center, nir_op_iadd, 0);
      nir_def *component = tile_operand(row, nir_op_imul, 1);
      CHECK(component && nir_def_as_alu(component)->src[0].swizzle[0] == channel);
   }
   ralloc_free(b.shader);
}

enum word_arm { WORD_THEN, WORD_ELSE, NO_ROUND, MISMATCHED_ARM, OTHER_CONDITION,
                NONZERO_FALLBACK, ORDERED_WORD, NO_BRANCH };

static void
check_branch_word(enum word_arm kind)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *pred = nir_ine_imm(&b, x, 3);
   nir_def *other = nir_ine_imm(&b, x, 4);
   bool flip = kind == WORD_ELSE || kind == MISMATCHED_ARM;
   nir_def *k = nir_bcsel(&b, kind == OTHER_CONDITION ? other : pred, flip ? x : zero, flip ? zero : x);
   nir_def *addr = nir_bcsel(&b, nir_ult_imm(&b, k, 1024), k, kind == NONZERO_FALLBACK ? x : zero);
   nir_if *branch = kind == NO_BRANCH ? NULL : nir_push_if(&b, pred);
   if (kind == WORD_ELSE)
      nir_push_else(&b, branch);
   if (kind != NO_ROUND)
      addr = nir_iand_imm(&b, addr, ~3u);
   nir_def *desc = nir_bindless_resource_ir3(&b, 32, zero, .desc_set = PIANO_DIRECT_STORAGE_SET);
   nir_def *v = nir_load_ssbo(&b, 1, 32, desc, addr, .align_mul = 4,
                              .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER |
                                        (kind == ORDERED_WORD ? ACCESS_VOLATILE : 0));
   if (branch)
      nir_pop_if(&b, branch);
   bool expect = kind <= NO_ROUND;
   CHECK(nir_shader_intrinsics_pass(b.shader, fold_branch_word_zero,
                                    nir_metadata_control_flow, NULL) == expect);
   CHECK(nir_def_as_intrinsic(v)->src[1].ssa == (expect ? zero : addr));
   ralloc_free(b.shader);
}

enum payload_case { PACK_PAYLOAD, RAW_TAG, ESCAPED_MASK, RAW_DATA, PAYLOAD_FALLBACK,
                    WRONG_PEER, PAST_PEER, READ_LATER, BAD_STORE, EXTRA_WRITER,
                    NO_RELEASE, NO_REUSE_JOIN, BAD_PREFIX, VOLATILE_PAIR, SHORT_RECORD };

static void
check_payload(enum payload_case kind, unsigned size)
{
   nir_builder b = fixture();
   b.shader->info.workgroup_size[0] = size;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.shared_size = 32 + 20 * size - (kind == SHORT_RECORD);
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *base = nir_imm_int(&b, 32);
   nir_def *write = nir_iadd(&b, base, nir_imul_imm(&b, x, kind == BAD_STORE ? 16 : 20));
   nir_def *v = nir_load_shared(&b, 1, 32, nir_imm_int(&b, kind == BAD_PREFIX ? 32 : 28), .align_mul = 4);
   nir_store_shared(&b, nir_vec4(&b, v, x, v, x), write, .align_mul = 4);
   nir_store_shared(&b, x, write, .base = 16, .align_mul = 4);
   if (kind != NO_RELEASE)
      barrier(&b, nir_var_mem_shared);
   if (kind == EXTRA_WRITER)
      nir_store_shared(&b, x, write, .align_mul = 4);
   nir_def *peer = kind == PAST_PEER ? nir_iadd_imm(&b, x, 1) : nir_iand_imm(&b, x, ~9u);
   nir_def *read = nir_iadd(&b, base, nir_imul_imm(&b, peer, 20));
   nir_def *flag = nir_load_shared(&b, 1, 32, read, .base = 16, .align_mul = 4);
   nir_def *valid = nir_ine_imm(&b, flag, 0);
   nir_def *word = nir_load_shared(&b, 1, 32, kind == WRONG_PEER ? write : read,
                                   .base = 12, .align_mul = 4,
                                   .access = kind == VOLATILE_PAIR ? ACCESS_VOLATILE : 0);
   nir_bcsel(&b, valid, word, nir_imm_int(&b, kind == PAYLOAD_FALLBACK));
   if (kind == RAW_TAG)
      nir_iadd(&b, flag, x);
   if (kind == ESCAPED_MASK)
      nir_b2i32(&b, valid);
   if (kind == RAW_DATA)
      nir_iadd(&b, word, x);
   if (kind != NO_REUSE_JOIN)
      barrier(&b, nir_var_mem_shared);
   if (kind == READ_LATER)
      nir_load_shared(&b, 1, 32, write, .align_mul = 4);
   CHECK(pack_tile_payload(b.shader, 64, 16) == (kind == PACK_PAYLOAD));
   if (kind == PACK_PAYLOAD) {
      CHECK(b.shader->info.shared_size == 32 + 16 * size);
      CHECK(count_ops(&b, nir_intrinsic_store_shared) == 1);
      CHECK(count_ops(&b, nir_intrinsic_barrier) == 2);
      CHECK(count_ops(&b, nir_intrinsic_load_shared) == 2);
      for (unsigned i = 0; i < size; ++i) {
         uint32_t addr;
         CHECK(lane_word(nir_def_as_intrinsic(word), i, 64, b.shader->info.shared_size, &addr));
         CHECK(addr * 4 == 32 + (i & ~9u) * 16 + 12);
      }
   }
   nir_validate_shader(b.shader, "packed exchange");
   ralloc_free(b.shader);
}

/* Substitute actual hardware and UBO values after specialization. Check
 * the complete vector, the original count and the folded predicate. */
static bool
grid_values(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   unsigned *inputs = data;
   if (intr->intrinsic != nir_intrinsic_load_workgroup_id &&
       intr->intrinsic != nir_intrinsic_load_num_workgroups)
      return false;
   if (intr->intrinsic == nir_intrinsic_load_num_workgroups)
      inputs += 3;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def_replace(&intr->def, nir_imm_ivec3(b, inputs[0], inputs[1], inputs[2]));
   return true;
}

static void
check_grid(unsigned axis, unsigned n, unsigned i, unsigned mismatch)
{
   nir_builder b = fixture();
   nir_def *id = nir_load_workgroup_id(&b);
   nir_def *size = nir_load_num_workgroups(&b);
   nir_def *limit = nir_channel(&b, size, mismatch == 1 ? (axis + 1) % 3 : axis);
   nir_def *test = nir_ieq(&b, nir_channel(&b, id, axis), nir_iadd_imm(&b, limit, mismatch == 2 ? -2 : -1));
   if (mismatch == 3)
      nir_barrier(&b, .execution_scope = SCOPE_NONE, .memory_scope = SCOPE_DEVICE,
                  .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_global);
   nir_store_shared(&b, id, nir_imm_int(&b, 0), .align_mul = 4);
   nir_store_shared(&b, nir_b2i32(&b, test), nir_imm_int(&b, 16), .align_mul = 4);
   nir_store_shared(&b, size, nir_imm_int(&b, 32), .align_mul = 4);
   bool last = i + 1 == n;
   nir_opt_copy_prop(b.shader);
   CHECK(partition_grid(b.shader, PIANO_GRID_WHOLE) == (mismatch ? 0 : axis + 1));
   CHECK(partition_grid(b.shader, last ? PIANO_GRID_LAST : PIANO_GRID_PREFIX) == (mismatch ? 0 : axis + 1));
   nir_validate_shader(b.shader, "grid partition");
   if (!mismatch) {
      unsigned inputs[] = {1, 2, 3, 4, 5, 6};
      inputs[axis] = last ? 0 : i;
      inputs[axis + 3] = n;
      nir_shader_intrinsics_pass(b.shader, grid_values, nir_metadata_control_flow, inputs);
      while (nir_opt_constant_folding(b.shader)) {}
      nir_foreach_block(block, b.impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *store = nir_instr_as_intrinsic(instr);
            CHECK(store->intrinsic == nir_intrinsic_store_shared);
            unsigned offset = nir_src_as_uint(store->src[1]);
            for (unsigned j = 0; j < store->num_components; ++j) {
               nir_scalar s = nir_scalar_resolved(store->src[0].ssa, j);
               unsigned want = offset == 16 ? last : offset == 32 ? inputs[3 + j] :
                               j == axis ? i : inputs[j];
               CHECK(nir_scalar_is_const(s) && nir_scalar_as_uint(s) == want);
            }
         }
      }
   }
   ralloc_free(b.shader);
}

enum root_case { STATIC_ROOT, OTHER_KIND, OTHER_SINK, BAD_REMAINDER, WRONG_TABLE,
                 RAW_LOAD, RAW_ATOMIC, POINTER_STORE, EXTRA_OFFSET, DYNAMIC_OFFSET,
                 DIRECT_READ, OFFSET_READ, SECOND_WORD, EXCESS_WORD };

static nir_def *
test_field(nir_builder *b, unsigned byte, unsigned table)
{
   return nir_pack_64_2x32(b, nir_load_ubo(b, 2, 32, nir_imm_int(b, table),
                            nir_imm_int(b, byte), .align_mul = 8, .range_base = byte, .range = 8));
}

static void
check_writer_span(void)
{
   nir_builder b = fixture();
   nir_def *len = test_field(&b, 112, PIANO_DIRECT_AIR_ROOT_UBO);
   nir_def *off = nir_u2u64(&b, nir_load_local_invocation_index(&b));
   nir_def *enough = nir_uge(&b, len, nir_imm_int64(&b, 8));
   nir_def *last = nir_iadd(&b, len, nir_imm_int64(&b, -8));
   nir_def *fits = nir_uge(&b, last, off);
   nir_def *guard = nir_iand(&b, enough, fits);
   nir_def *select = nir_bcsel(&b, guard, off, len);
   CHECK(extent_checked_span(select, off, 96, 0) == 8);
   CHECK(extent_checked_span(select, off, 96, 4) == 8);
   CHECK(!extent_checked_span(select, off, 96, 8));
   CHECK(!extent_checked_span(select, off, 128, 0));
   CHECK(!extent_checked_span(select, len, 96, 0));
   CHECK(!extent_checked_span(nir_bcsel(&b, fits, off, len), off, 96, 0));
   nir_def *wrong = nir_uge(&b, len, nir_imm_int64(&b, 4));
   CHECK(!extent_checked_span(nir_bcsel(&b, nir_iand(&b, wrong, fits), off, len), off, 96, 0));
   ralloc_free(b.shader);
}

static void
check_root(enum root_case kind)
{
   nir_builder b = fixture();
   unsigned table = PIANO_DIRECT_AIR_ROOT_UBO;
   nir_def *base = test_field(&b, 96, kind == WRONG_TABLE ? table - 1 : table);
   nir_def *sink = test_field(&b, kind == OTHER_SINK ? 64 : 32, table);
   nir_def *bias = test_field(&b, kind == OTHER_KIND ? 112 : 120, table);
   nir_def *x = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
   nir_def *off = nir_iadd(&b, bias, nir_u2u64(&b, kind == DYNAMIC_OFFSET ?
                           nir_load_shared(&b, 1, 32, x, .align_mul = 4) : nir_ishl_imm(&b, x, 2)));
   nir_def *low = nir_iand_imm(&b, nir_unpack_64_2x32_split_x(&b, off), kind == BAD_REMAINDER ? 7 : 3);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *rem = nir_pack_64_2x32_split(&b, low, zero);
   nir_def *ptr = nir_iadd(&b, base, nir_iadd(&b, off, nir_ineg(&b, rem)));
   nir_def *ok = nir_ult_imm(&b, x, 128);
   nir_def *part = nir_bcsel(&b, ok, nir_build_alu1(&b, nir_op_u2u32, low), zero);
   nir_def *index = nir_ushr_imm(&b, part, 2);
   if (kind == SECOND_WORD || kind == EXCESS_WORD)
      index = nir_iadd_imm(&b, index, kind == SECOND_WORD ? 1 : 16);
   nir_def *delta = nir_ishl_imm(&b, nir_u2u64(&b, index), 2);
   nir_def *addr = nir_iadd(&b, nir_bcsel(&b, ok, ptr, sink), delta);
   if (kind == DIRECT_READ)
      nir_load_global(&b, 1, 32, addr, .align_mul = 4);
   else if (kind >= OFFSET_READ)
      nir_load_global_offset(&b, 1, 32, addr, zero, .align_mul = 4);
   else
      nir_store_global_offset(&b, x, addr, kind == EXTRA_OFFSET ? x : zero, .align_mul = 4);
   if (kind == RAW_LOAD)
      nir_load_global(&b, 1, 32, base, .align_mul = 4);
   if (kind == POINTER_STORE)
      nir_store_global_offset(&b, x, base, zero, .align_mul = 4);
   if (kind == RAW_ATOMIC)
      nir_global_atomic(&b, 32, base, x, .atomic_op = nir_atomic_op_iadd);
   struct piano_direct_intervals bounds = {0};
   uint32_t opaque = 2;
   uint32_t mask = bounded_root_accesses(b.shader, &bounds, kind >= DIRECT_READ ? 0 : 2, &opaque);
   if (kind == STATIC_ROOT || (kind >= DIRECT_READ && kind <= SECOND_WORD)) {
      CHECK(mask == 2 && bounds.root[1] && bounds.root[1] <= bounds.count);
      struct piano_interval_term term = bounds.terms[bounds.root[1] - 1];
      CHECK(term.op == PIANO_ACCESS && term.aux == 128);
      CHECK(term.value == (kind == SECOND_WORD ? (4u << 16) + 4 : 4));
   } else {
      CHECK(!mask || bounds.root[1] == UINT8_MAX);
      if (!mask)
         CHECK(opaque == UINT32_MAX);
   }
   ralloc_free(b.shader);
}

static void
check_coordinates(void)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *y = nir_iadd_imm(&b, x, 1);
   nir_def *coord = nir_vec4(&b, x, y, x, y);
   nir_def *limits = nir_imm_ivec4(&b, 3, 5, 7, 11);
   nir_def *yes = nir_imm_true(&b), *no = nir_imm_false(&b);
   nir_def *mask = nir_vec4(&b, yes, no, yes, yes);
   nir_def *any = nir_ior(&b, nir_ult(&b, coord, limits), mask);
   nir_def *checked = nir_ball_iequal4(&b, any, nir_replicate(&b, yes, 4));
   CHECK(!storage_coordinate(checked, nir_get_scalar(x, 0)).def);
   nir_scalar bound = storage_coordinate(checked, nir_get_scalar(y, 0));
   CHECK(bound.def && nir_scalar_is_const(bound) && nir_scalar_as_uint(bound) == 5);

   nir_def *high = nir_ige(&b, coord, limits);
   for (unsigned i = 0; i < 3; ++i) {
      nir_def *low = nir_ilt(&b, i == 1 ? limits : coord, nir_imm_zero(&b, 4, 32));
      nir_def *bad = nir_bany_inequal4(&b, nir_ior(&b, high, low), nir_replicate(&b, no, 4));
      nir_def *guard = nir_bcsel(&b, bad, i == 2 ? yes : no, yes);
      nir_scalar limit = storage_coordinate(guard, nir_get_scalar(x, 0));
      CHECK(i ? !limit.def : limit.def && nir_scalar_as_uint(limit) == 3);
   }
   ralloc_free(b.shader);
}

static void
check_offset_select(void)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *push = nir_load_ubo(&b, 2, 32, nir_imm_int(&b, PIANO_DIRECT_AIR_UBO),
                                nir_imm_int(&b, 8), .align_mul = 4, .range_base = 8, .range = 8);
   nir_def *cond = nir_ieq_imm(&b, x, 0);
   nir_def *off = nir_bcsel(&b, cond, nir_channel(&b, push, 1), nir_imm_int(&b, 0));
   nir_def *k = nir_imm_int(&b, 28);
   nir_def *masked = nir_bcsel(&b, cond, k, nir_imm_int(&b, 0));
   CHECK(storage_prefix(masked, 2, 8) == 120);
   CHECK(!storage_prefix(off, 2, 4));
   CHECK(!storage_prefix(k, 2, 4));
   CHECK(!storage_prefix(masked, 31, 4));
   CHECK(!storage_prefix(masked, 32, 4));
   CHECK(!storage_prefix(nir_bcsel(&b, cond, k, x), 2, 8));
   struct piano_direct_intervals bounds = {0};
   storage_guarded_access(&bounds, 0, nir_get_scalar(off, 0), 0, 16, b.shader->info.workgroup_size, false, 0, 0, NULL);
   CHECK(bounds.root[0] == 4);
   CHECK(bounds.terms[0].op == PIANO_PUSH_WORD && bounds.terms[0].value == 3);
   CHECK(bounds.terms[1].op == PIANO_CONSTANT && bounds.terms[1].value == 0);
   CHECK(bounds.terms[2].op == PIANO_UNION && bounds.terms[2].a == 1 && bounds.terms[2].b == 2);
   CHECK(bounds.terms[3].op == PIANO_ACCESS && bounds.terms[3].value == 16);
   nir_def *bad = nir_bcsel(&b, cond, off, nir_imm_int(&b, -4));
   storage_guarded_access(&bounds, 0, nir_get_scalar(bad, 0), 0, 16, b.shader->info.workgroup_size, false, 0, 0, NULL);
   CHECK(bounds.root[0] == UINT8_MAX);
   ralloc_free(b.shader);
}

static void
check_output_merge(unsigned fault)
{
   nir_builder b = fixture();
   nir_def *x = nir_load_local_invocation_index(&b);
   nir_def *inside = nir_ult_imm(&b, x, 3);
   nir_def *left = nir_ult_imm(&b, x, 4);
   nir_def *right = nir_ult_imm(&b, x, 5);
   nir_def *addr = nir_u2u64(&b, x);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_push_if(&b, inside);
   for (unsigned path = 0; path < 2; ++path) {
      if (path)
         nir_push_else(&b, NULL);
      for (unsigned i = 0; i < 2; ++i) {
         if (path)
            nir_push_if(&b, i ? right : left);
         nir_def *data = nir_iadd_imm(&b, x, i + (path && fault == 1));
         nir_push_if(&b, path && fault == 2 ? right : left);
         nir_def *v = nir_imul_imm(&b, data, 3);
         // A nested read may be shared only on identical execution paths.
         // For the last three mutations the reads have no data users, so
         // comparing just the stored values would miss the discrepancy.
         if (!fault || fault >= 7) {
            if (path && fault == 7)
               nir_push_if(&b, right);
            nir_def *load = nir_load_ssbo(&b, 1, 32, zero, path && fault == 8 ? x : zero,
               .align_mul = 4, .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER |
                                          (path && fault == 9 ? ACCESS_VOLATILE : 0));
            if (!fault)
               v = nir_iadd(&b, v, load);
            if (path && fault == 7)
               nir_pop_if(&b, NULL);
         }
         nir_push_else(&b, NULL);
         nir_pop_if(&b, NULL);
         nir_def *value = nir_if_phi(&b, v, zero);
         if (fault == 3)
            nir_barrier(&b, .execution_scope = SCOPE_WORKGROUP);
         if (fault == 4 && !path)
            nir_load_ssbo(&b, 1, 32, zero, zero, .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
         if (fault != 5 || !path)
            nir_store_global_offset(&b, value, addr, path && fault == 6 ? x : zero, .align_mul = 4);
         if (path)
            nir_pop_if(&b, NULL);
      }
   }
   nir_pop_if(&b, NULL);
   nir_validate_shader(b.shader, "before export sharing");
   CHECK(share_tile_outputs(b.shader) == !fault);
   nir_validate_shader(b.shader, "after export sharing");
   CHECK(count_ops(&b, nir_intrinsic_store_global_offset) == (fault && fault != 5 ? 4 : 2));
   ralloc_free(b.shader);
}

static void
check_lane_limit(void)
{
   nir_builder b = fixture();
   b.shader->info.workgroup_size[0] = 128;
   b.shader->info.workgroup_size[1] = 1;
   nir_def *id = nir_iadd(&b, nir_imul(&b, nir_load_subgroup_id(&b), nir_load_subgroup_size(&b)),
                          nir_load_subgroup_invocation(&b));
   nir_def *byte = nir_ishl_imm(&b, id, 2);
   CHECK(lane_limit(byte, 508, 128, 64));
   CHECK(!lane_limit(byte, 507, 128, 64));
   CHECK(!lane_limit(nir_channel(&b, nir_load_workgroup_id(&b), 0), 508, 128, 64));
   ralloc_free(b.shader);
}


/* ---- Cooperative tile fill ----
 *
 * A NIR interpreter over the invocations of a 128-thread workgroup. Every
 * value is an integer; a buffer read answers a hash of (descriptor,
 * offset), so the same address always yields the same value, and every
 * shared store is recorded as (address, value). A collective needs the
 * lanes that reach it: a first pass runs every thread to collect those
 * sets, a second pass reads them. */

enum { COOP_UBO_M, COOP_UBO_K0, COOP_UBO_LDA, COOP_UBO_K, COOP_UBO_COUNT };

struct interp {
   nir_function_impl *impl;
   struct {
      bool set;
      uint64_t value;
   } *values;
   const nir_instr *collectives[4];
   uint32_t reached[4][4];
   unsigned collective_count;
   bool measure;
   unsigned lane, budget;
   nir_block *pred;
   bool broke;
   uint64_t uniforms[COOP_UBO_COUNT];
   FILE *stores;
};

static uint64_t
interp_value(struct interp *run, nir_scalar s)
{
   if (nir_scalar_is_const(s))
      return nir_scalar_as_uint(s);
   CHECK(s.def->index * 4 + s.comp < run->impl->ssa_alloc * 4);
   CHECK(run->values[s.def->index * 4 + s.comp].set);
   return run->values[s.def->index * 4 + s.comp].value;
}

static void
interp_set(struct interp *run, nir_def *def, unsigned comp, uint64_t value)
{
   run->values[def->index * 4 + comp].set = true;
   run->values[def->index * 4 + comp].value = value;
}

/* Whether lane of the measured run reached a collective. The first pass
 * records the reach of every lane; later passes only read. */
static unsigned
interp_reached(struct interp *run, const nir_instr *instr, unsigned lane)
{
   if (run->measure) {
      unsigned i;
      for (i = 0; i < run->collective_count && run->collectives[i] != instr; ++i)
         ;
      CHECK(i < ARRAY_SIZE(run->collectives));
      if (i == run->collective_count)
         run->collectives[run->collective_count++] = instr;
      run->reached[i][run->lane / 32] |= 1u << (run->lane % 32);
      return 0;
   }
   for (unsigned i = 0; i < run->collective_count; ++i)
      if (run->collectives[i] == instr)
         return (run->reached[i][lane / 32] >> (lane % 32)) & 1;
   CHECK(!"collective without a measured reach");
   return 0;
}

static bool
interp_instr(struct interp *run, nir_instr *instr)
{
   CHECK(run->budget--);
   uint64_t v[3] = {0};
   switch (instr->type) {
   case nir_instr_type_load_const: {
      nir_load_const_instr *c = nir_instr_as_load_const(instr);
      for (unsigned i = 0; i < c->def.num_components; ++i)
         interp_set(run, &c->def, i, nir_const_value_as_uint(c->value[i], c->def.bit_size));
      return true;
   }
   case nir_instr_type_phi: {
      nir_phi_instr *phi = nir_instr_as_phi(instr);
      nir_foreach_phi_src(src, phi)
         if (src->pred == run->pred) {
            interp_set(run, &phi->def, 0, interp_value(run, nir_get_scalar(src->src.ssa, 0)));
            return true;
         }
      CHECK(!"phi without a source for the predecessor");
   }
   case nir_instr_type_alu: {
      nir_alu_instr *alu = nir_instr_as_alu(instr);
      CHECK(alu->def.num_components == 1);
      for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; ++i)
         v[i] = interp_value(run, (nir_scalar){alu->src[i].src.ssa, alu->src[i].swizzle[0]});
      const unsigned bits = alu->def.bit_size == 64 ? 64 : 32;
      const uint64_t mask = bits == 64 ? ~0ull : 0xffffffffu, sign = 1ull << (bits - 1);
      const int64_t a = (v[0] ^ sign) - sign, b = (v[1] ^ sign) - sign;
      switch (alu->op) {
      case nir_op_iadd: v[0] = (v[0] + v[1]) & mask; break;
      case nir_op_isub: v[0] = (v[0] - v[1]) & mask; break;
      case nir_op_imul: v[0] = (v[0] * v[1]) & mask; break;
      case nir_op_ishl: v[0] = (v[0] << (v[1] & (bits - 1))) & mask; break;
      case nir_op_ushr: v[0] = v[0] >> (v[1] & (bits - 1)); break;
      case nir_op_iand: v[0] &= v[1]; break;
      case nir_op_ior: v[0] |= v[1]; break;
      case nir_op_ixor: v[0] ^= v[1]; break;
      case nir_op_inot: v[0] = !v[0]; break;
      case nir_op_mov: break;
      case nir_op_ine: v[0] = v[0] != v[1]; break;
      case nir_op_ieq: v[0] = v[0] == v[1]; break;
      case nir_op_ult: v[0] = v[0] < v[1]; break;
      case nir_op_uge: v[0] = v[0] >= v[1]; break;
      case nir_op_ilt: v[0] = a < b; break;
      case nir_op_ige: v[0] = a >= b; break;
      case nir_op_bcsel: v[0] = v[0] ? v[1] : v[2]; break;
      case nir_op_u2u64: case nir_op_u2u32: v[0] &= mask; break;
      case nir_op_u2u1: v[0] = v[0] != 0; break;
      case nir_op_b2i32: case nir_op_b2i64: v[0] = v[0] ? 1 : 0; break;
      default:
         fprintf(stderr, "interpreter: alu op %s\n", nir_op_infos[alu->op].name);
         CHECK(!"unsupported alu");
      }
      interp_set(run, &alu->def, 0, v[0]);
      return true;
   }
   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      for (unsigned i = 0; i < nir_intrinsic_infos[intr->intrinsic].num_srcs; ++i)
         v[i] = interp_value(run, nir_get_scalar(intr->src[i].ssa, 0));
      const unsigned subgroup = (run->lane / 64) * 64;
      switch (intr->intrinsic) {
      case nir_intrinsic_load_local_invocation_index:
      case nir_intrinsic_load_local_invocation_id:
         v[0] = run->lane;
         break;
      case nir_intrinsic_load_subgroup_invocation: v[0] = run->lane % 64; break;
      case nir_intrinsic_load_subgroup_id: v[0] = run->lane / 64; break;
      case nir_intrinsic_load_subgroup_size: v[0] = 64; break;
      case nir_intrinsic_load_workgroup_id: v[0] = 0; break;
      case nir_intrinsic_load_ubo:
         CHECK(v[0] == 0 && !(v[1] & 3) && v[1] / 4 < COOP_UBO_COUNT);
         v[0] = run->uniforms[v[1] / 4];
         break;
      case nir_intrinsic_bindless_resource_ir3:
         break;
      case nir_intrinsic_load_ssbo:
         v[0] = ((v[1] ^ (v[0] << 3)) * 0x9e3779b1u) & 0xffffffffu;
         break;
      case nir_intrinsic_ballot: {
         /* The words of the calling invocation's 64-lane subgroup. */
         uint64_t words[4] = {0};
         for (unsigned i = 0; i < 64; ++i)
            words[i / 32] |= (uint64_t)interp_reached(run, instr, subgroup + i) << (i % 32);
         for (unsigned i = 0; i < 4; ++i)
            interp_set(run, &intr->def, i, words[i]);
         return true;
      }
      case nir_intrinsic_reduce: {
         CHECK(nir_intrinsic_cluster_size(intr) == 32 &&
               nir_intrinsic_reduction_op(intr) == nir_op_iadd);
         /* The lanes of the calling invocation's cluster that reach it. */
         const unsigned cluster = subgroup + (run->lane % 64) / 32 * 32;
         unsigned live = 0;
         for (unsigned i = 0; i < 32; ++i)
            live += interp_reached(run, instr, cluster + i);
         v[0] *= run->measure ? 32 : live;
         break;
      }
      case nir_intrinsic_store_shared:
         if (!run->measure)
            CHECK(fprintf(run->stores, "%llu %llu\n",
                          (unsigned long long)(v[1] + nir_intrinsic_base(intr)),
                          (unsigned long long)(v[0] & 0xffffffffu)) > 0);
         return true;
      case nir_intrinsic_load_shared:
         /* The consumer's view: the comparison covers the recorded image. */
         v[0] = 0x100 + v[0];
         break;
      case nir_intrinsic_barrier:
         return true;
      default:
         fprintf(stderr, "interpreter: intrinsic %s\n", nir_intrinsic_infos[intr->intrinsic].name);
         CHECK(!"unsupported intrinsic");
      }
      if (intr->def.num_components)
         interp_set(run, &intr->def, 0, v[0]);
      return true;
   }
   case nir_instr_type_undef:
      interp_set(run, &nir_instr_as_undef(instr)->def, 0, 0);
      return true;
   case nir_instr_type_jump:
      CHECK(nir_instr_as_jump(instr)->type == nir_jump_break);
      run->broke = true;
      return true;
   default:
      fprintf(stderr, "interpreter: instruction type %d\n", instr->type);
      CHECK(!"unsupported instruction");
   }
   return false;
}

/* Runs a control-flow list; true when a break is pending. */
static bool
interp_list(struct interp *run, struct exec_list *list)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      switch (node->type) {
      case nir_cf_node_block: {
         nir_block *block = nir_cf_node_as_block(node);
         nir_foreach_instr(instr, block)
            interp_instr(run, instr);
         run->pred = block;
         if (run->broke)
            return true;
         break;
      }
      case nir_cf_node_if: {
         nir_if *branch = nir_cf_node_as_if(node);
         struct exec_list *arm = interp_value(run, nir_get_scalar(branch->condition.ssa, 0))
                                    ? &branch->then_list : &branch->else_list;
         if (interp_list(run, arm))
            return true;
         break;
      }
      case nir_cf_node_loop: {
         nir_loop *loop = nir_cf_node_as_loop(node);
         while (!interp_list(run, &loop->body))
            ;
         run->broke = false;
         break;
      }
      default:
         CHECK(!"unsupported node");
      }
   }
   return false;
}

static int
compare_stores(const void *a, const void *b)
{
   return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Every shared store of every thread as a sorted set of "address value"
 * lines, so the order threads write in does not matter. */
static char **
interp_shader(nir_shader *shader, unsigned threads, const uint64_t *uniforms, size_t *count)
{
   struct interp run = {0};
   run.impl = nir_shader_get_entrypoint(shader);
   char *text = NULL;
   size_t bytes = 0;
   FILE *stream = open_memstream(&text, &bytes);
   CHECK(stream);
   for (unsigned pass = 0; pass < 2; ++pass) {
      run.measure = !pass;
      for (run.lane = 0; run.lane < threads; ++run.lane) {
         run.values = calloc(run.impl->ssa_alloc * 4, sizeof(*run.values));
         CHECK(run.values);
         memcpy(run.uniforms, uniforms, sizeof(run.uniforms));
         run.budget = 1 << 20;
         run.broke = false;
         run.stores = stream;
         CHECK(!interp_list(&run, &run.impl->body));
         free(run.values);
      }
   }
   CHECK(fclose(stream) == 0);
   char **lines = NULL;
   *count = 0;
   for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
      lines = realloc(lines, (*count + 1) * sizeof(*lines));
      CHECK(lines);
      lines[(*count)++] = line;
   }
   qsort(lines, *count, sizeof(*lines), compare_stores);
   return lines;
}

static bool
same_stores(char **a, size_t na, char **b, size_t nb)
{
   if (na != nb)
      return false;
   for (size_t i = 0; i < na; ++i)
      if (strcmp(a[i], b[i]))
         return false;
   return true;
}

static unsigned
count_instructions(nir_shader *shader)
{
   unsigned count = 0;
   nir_foreach_block(block, nir_shader_get_entrypoint(shader))
      nir_foreach_instr(instr, block)
         count++;
   return count;
}

/* Word s.comp of a ballot over wave lanes. The span is at most 64 bits, so
 * words 2 and 3 are zero even though the 64-bit shift would be undefined. */
static void
check_coop_ballot_words(void)
{
   nir_builder b = fixture();
   b.shader->info.workgroup_size[0] = 64;
   nir_def *ballot = nir_ballot(&b, 4, 32, nir_imm_true(&b));

   const struct {
      unsigned wave, word1;
      uint64_t expected[4];
   } cases[] = {
      {1, 0, {1, 0, 0, 0}},
      {32, 0, {3, 0, 0, 0}},
      {63, 1u << 30, {3, 1u << 30, 0, 0}},
      {64, 1u << 31, {3, 1u << 31, 0, 0}},
   };
   for (unsigned c = 0; c < ARRAY_SIZE(cases); ++c) {
      struct coop_lanes lanes = {0};
      lanes.words[0] = 3u; /* bits 0 and 1 */
      lanes.words[1] = cases[c].word1;
      for (unsigned comp = 0; comp < 4; ++comp) {
         unsigned budget = 16;
         uint64_t value = 0;
         CHECK(coop_value(nir_get_scalar(ballot, comp), 0, cases[c].wave, &lanes,
                          &budget, &value));
         CHECK(value == cases[c].expected[comp]);
      }
   }

   struct coop_lanes all = {.words = {~0u, ~0u, 0, 0}};
   uint64_t bits;
   CHECK(coop_ballot_bits(&all, 64, 0, 0, 0, &bits) && bits == 0);
   CHECK(coop_ballot_bits(&all, 64, 0, 0, 1, &bits) && bits == 1);
   CHECK(coop_ballot_bits(&all, 64, 0, 0, 63, &bits) && bits == 0x7fffffffffffffffull);
   CHECK(coop_ballot_bits(&all, 64, 0, 0, 64, &bits) && bits == ~0ull);
   ralloc_free(b.shader);
}

/* Word lane >> 5 of the ballot, as the translator selects it. */
static nir_def *
coop_word(nir_builder *b, nir_def *ballot, nir_def *lane)
{
   nir_def *word = nir_ushr_imm(b, lane, 5);
   nir_def *high = nir_bcsel(b, nir_ult_imm(b, word, 3), nir_channel(b, ballot, 2), nir_channel(b, ballot, 3));
   return nir_bcsel(b, nir_ult_imm(b, word, 1), nir_channel(b, ballot, 0),
                    nir_bcsel(b, nir_ult_imm(b, word, 2), nir_channel(b, ballot, 1), high));
}

/* The translator's Cluster32 prefix sum of the constant 1: the popcount of
 * the entering lanes below the calling lane, summed bit by bit. */
static nir_def *
coop_rank(nir_builder *b, nir_def *lane)
{
   nir_def *word = coop_word(b, nir_ballot(b, 4, 32, nir_imm_true(b)), lane);
   nir_def *below = nir_iadd_imm(b, nir_ishl(b, nir_imm_int(b, 1), lane), -1);
   nir_def *include = nir_iand(b, below, word);
   nir_def *acc = nir_imm_int(b, 0);
   for (unsigned k = 0; k < 32; ++k)
      acc = nir_iadd(b, acc, nir_iand_imm(b, nir_ushr_imm(b, include, k), 1));
   return acc;
}

static void
coop_barrier(nir_builder *b, unsigned scope)
{
   nir_barrier(b, .execution_scope = scope, .memory_scope = scope,
               .memory_semantics = NIR_MEMORY_ACQ_REL,
               .memory_modes = scope == SCOPE_WORKGROUP ? nir_var_mem_shared
                                                        : nir_var_mem_shared | nir_var_mem_ssbo);
}

enum coop_case {
   COOP_OK, COOP_PARTIAL, COOP_LANE_ADDRESS, COOP_LIVE_OUT, COOP_LOAD_SHARED,
   COOP_NO_BARRIER, COOP_DUPLICATE, COOP_MISSING, COOP_RAGGED_ROWS, COOP_OVERLAP
};

struct coop_shape {
   unsigned rows_a, rows_b;
   bool wide, ballot, guard, tail_barrier;
};

/* A 128-thread group whose SIMD group 0 copies two R x 16 tiles of a
 * matrix product into shared memory from the rank its collectives give
 * each lane, with a bounds test on every load and store, the other SIMD
 * groups waiting at the threadgroup barrier. */
static nir_shader *
coop_fixture(const struct coop_shape *shape, enum coop_case kind)
{
   static const nir_shader_compiler_options options = {0};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "coop");
   b.shader->info.workgroup_size_variable = false;
   b.shader->info.workgroup_size[0] = 128;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;
   b.shader->info.shared_size = 8192;
   const unsigned bits = shape->wide ? 64 : 32;
   nir_def *zero = nir_imm_intN_t(&b, 0, bits), *one = nir_imm_intN_t(&b, 1, bits);
   nir_def *thread = nir_load_local_invocation_index(&b);
   nir_def *group = nir_ushr_imm(&b, thread, 5);
   nir_def *lane = nir_load_subgroup_invocation(&b);
   nir_def *m = test_ubo(&b, 0, 0, 1), *k0 = test_ubo(&b, 0, 4, 1);
   nir_def *lda = test_ubo(&b, 0, 8, 1), *kmax = test_ubo(&b, 0, 12, 1);
   nir_def *left = nir_bindless_resource_ir3(&b, 32, nir_imm_int(&b, 0), .desc_set = 1);
   nir_def *enter = nir_ieq_imm(&b, group, 0);
   if (!shape->guard)
      enter = nir_iand(&b, enter, nir_ult_imm(&b, lane, 16));
   if (kind == COOP_PARTIAL)
      enter = nir_iand(&b, enter, nir_ult_imm(&b, lane, 20));
   if (kind == COOP_MISSING)
      enter = nir_iand(&b, enter, nir_ult_imm(&b, lane, 10));
   nir_def *rank32 = NULL;
   nir_push_if(&b, enter);
   {
      rank32 = shape->ballot ? coop_rank(&b, lane)
                             : nir_iand_imm(&b, lane, kind == COOP_DUPLICATE ? 15 : 31);
      nir_def *rank = shape->wide ? nir_u2u64(&b, rank32) : rank32;
      nir_def *stride;
      if (shape->ballot) {
         stride = nir_reduce(&b, nir_imm_int(&b, 1), .reduction_op = nir_op_iadd, .cluster_size = 32);
         if (shape->wide)
            stride = nir_u2u64(&b, stride);
      } else {
         stride = nir_imm_intN_t(&b, 32, bits);
      }
      nir_def *inside = nir_ult_imm(&b, rank32, 16);
      const unsigned rows[2] = {shape->rows_a, shape->rows_b};
      for (unsigned tile = 0; tile < 2; ++tile) {
         /* The second tile starts one row early when the fills must meet. */
         const unsigned base = tile ? (shape->rows_a - (kind == COOP_OVERLAP)) * 64 : 0;
         nir_loop *loop = nir_push_loop(&b);
         nir_phi_instr *row = counter(&b, loop, zero);
         nir_def *row32 = shape->wide ? nir_u2u32(&b, &row->def) : &row->def;
         nir_def *line = nir_iadd(&b, nir_channel(&b, nir_load_workgroup_id(&b), 0), row32);
         if (shape->guard)
            nir_push_if(&b, inside);
         {
            nir_loop *cols = nir_push_loop(&b);
            nir_phi_instr *col = counter(&b, cols, rank);
            nir_def *c32 = shape->wide ? nir_u2u32(&b, &col->def) : &col->def;
            nir_def *k = nir_iadd(&b, k0, c32);
            nir_def *address = nir_iadd(&b, nir_imul(&b, k, lda), line);
            if (kind == COOP_LANE_ADDRESS)
               address = nir_iadd(&b, address, group);
            nir_def *stored = nir_imm_int(&b, 0);
            nir_push_if(&b, nir_iand(&b, nir_ult(&b, line, m), nir_ult(&b, k, kmax)));
            stored = nir_load_ssbo(&b, 1, 32, left, nir_ishl_imm(&b, address, 2),
                                   .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER, .align_mul = 4);
            nir_pop_if(&b, NULL);
            nir_def *value = nir_if_phi(&b, stored, nir_imm_int(&b, 0));
            nir_def *row16 = nir_ishl_imm(&b, &row->def, 4);
            nir_def *offset = nir_ishl_imm(&b, nir_iadd(&b, c32, shape->wide ? nir_u2u32(&b, row16) : row16), 2);
            coop_barrier(&b, SCOPE_SUBGROUP);
            if (kind == COOP_LOAD_SHARED)
               nir_load_shared(&b, 1, 32, offset, .align_mul = 4);
            nir_push_if(&b, nir_uge(&b, nir_imm_int(&b, 8188), nir_iadd_imm(&b, offset, base)));
            nir_store_shared(&b, value, offset, .base = base, .align_mul = 4);
            nir_pop_if(&b, NULL);
            nir_def *next = nir_iadd(&b, &col->def, stride);
            nir_break_if(&b, nir_uge_imm(&b, next, 16));
            backedge(&b, cols, col, next);
            nir_pop_loop(&b, cols);
         }
         if (shape->guard)
            nir_pop_if(&b, NULL);
         if (shape->tail_barrier)
            coop_barrier(&b, SCOPE_SUBGROUP);
         nir_def *next = nir_iadd(&b, &row->def, one);
         nir_break_if(&b, nir_uge_imm(&b, &row->def, rows[tile] - 1));
         backedge(&b, loop, row, next);
         nir_pop_loop(&b, loop);
      }
   }
   nir_pop_if(&b, NULL);
   if (kind == COOP_LIVE_OUT) {
      /* A value of the region read after it. */
      nir_def *escaped = nir_if_phi(&b, rank32, nir_imm_int(&b, 0));
      nir_store_shared(&b, escaped, nir_imm_int(&b, 4096), .align_mul = 4);
   }
   if (kind != COOP_NO_BARRIER)
      barrier(&b, nir_var_mem_shared);
   nir_def *read = nir_load_shared(&b, 1, 32, nir_ishl_imm(&b, thread, 2), .align_mul = 4);
   nir_store_shared(&b, read, nir_iadd_imm(&b, nir_ishl_imm(&b, thread, 2), 3072), .align_mul = 4);
   return b.shader;
}

/* The original and the widened fill write the same shared cells with the
 * same values, raw and after the cleanups the compiler runs; a fill the
 * proof does not cover stays as it was. */
static void
check_coop(const struct coop_shape *shape, enum coop_case kind, bool widened)
{
   /* Ragged bounds: rows from 20 and columns from 50 read as zero. */
   const uint64_t uniforms[COOP_UBO_COUNT] = {20, 0, 64, 50};
   nir_shader *shader = coop_fixture(shape, kind);
   size_t count;
   char **before = interp_shader(shader, 128, uniforms, &count);
   /* Two tiles and the consumer's readback; a duplicated rank stores every
    * cell of the 32 entering lanes twice, a missing one stores 10 columns. */
   const size_t tile_rows = shape->rows_a + shape->rows_b;
   const size_t tile_cells = tile_rows * (kind == COOP_DUPLICATE ? 32 : kind == COOP_MISSING ? 10 : 16);
   const size_t cells = tile_cells + 128 + (kind == COOP_LIVE_OUT ? 128 : 0);
   CHECK(count == cells);
   nir_shader *copy = nir_shader_clone(NULL, shader);
   const unsigned instructions = count_instructions(copy);
   CHECK(widen_coop_tile_fill(copy, 64) == widened);
   if (widened) {
      size_t raw;
      char **stores = interp_shader(copy, 128, uniforms, &raw);
      CHECK(same_stores(before, count, stores, raw));
      NIR_PASS(_, copy, nir_opt_copy_prop);
      NIR_PASS(_, copy, nir_opt_dce);
      NIR_PASS(_, copy, nir_opt_dead_cf);
      NIR_PASS(_, copy, nir_opt_loop_unroll);
      NIR_PASS(_, copy, nir_opt_dce);
      free(stores);
      stores = interp_shader(copy, 128, uniforms, &raw);
      CHECK(same_stores(before, count, stores, raw));
      /* Straight-line fills: the collectives, the subgroup barriers and
       * the bounds tests are gone. */
      nir_foreach_block(block, nir_shader_get_entrypoint(copy))
         nir_foreach_instr(instr, block) {
            CHECK(instr->type != nir_instr_type_intrinsic ||
                  (nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_reduce &&
                   nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_ballot));
         }
      free(stores);
   } else {
      CHECK(count_instructions(copy) == instructions);
      size_t after;
      char **stores = interp_shader(copy, 128, uniforms, &after);
      CHECK(same_stores(before, count, stores, after));
      free(stores);
   }
   ralloc_free(copy);
   ralloc_free(shader);
}

int main(void)
{
   glsl_type_singleton_init_or_ref();
   check_lane_limit();
   check_high_half(0x0000ffff, 0xffff0000, true);
   check_high_half(0x0000ffff, 0xfffe0000, true);
   check_high_half(0x00000fff, 0xfffff000, false);
   check_high_half(0x0001ffff, 0xffff0000, false);
   for (enum adjacent_case kind = ADJ_OK; kind <= ADJ_BRANCH; ++kind)
      check_adjacent(kind, 2);
   check_adjacent(ADJ_OK, 3);
   check_adjacent(ADJ_OK, 4);
   check_adjacent(ADJ_REVERSED, 4);
   for (unsigned v = 0; v <= 4; ++v)
      for (unsigned n = 2; n <= 4; ++n)
         check_adjacent_window(ADJ_OK, n, v);
   for (unsigned n = 2; n <= 4; ++n)
      check_adjacent_window(ADJ_REVERSED, n, 0);
   for (enum adjacent_case kind = ADJ_SLOT; kind <= ADJ_BRANCH; ++kind)
      if (kind != ADJ_TOO_FAR)
         check_adjacent_window(kind, 4, 0);
   for (unsigned v = 0; v <= 5; ++v)
      check_adjacent_window(ADJ_MONOTONE, 4, v);
   for (unsigned v = 0; v <= 4; ++v)
      check_adjacent_window(ADJ_PREDICATE, 4, v);
   check_adjacent_window(ADJ_LIMIT_STRADDLE, 4, 0);
   check_adjacent_window(ADJ_LIMIT_STRADDLE, 2, 1);
   check_adjacent_window(ADJ_LIMIT_STRADDLE, 4, 2);
   check_adjacent_window(ADJ_LIMIT_STRADDLE, 4, 3);
   check_adjacent_window(ADJ_BASE, 4, 0);
   check_adjacent_window(ADJ_BASE, 4, 1);
   for (unsigned mode = 0; mode <= 4; ++mode)
      check_adjacent_bvh_node(mode);
   check_half_rounding(nir_op_fadd, 1, 0x1p-11f, true, true, true);
   check_half_rounding(nir_op_fadd, 0x1.004p0f, 0x1p-11f, false, true, true);
   check_half_rounding(nir_op_fadd, 1, 0x1.001p-11f, true, false, false);
   check_half_rounding(nir_op_fsub, 0, 0x1p-24f, true, true, true);
   check_half_rounding(nir_op_fmul, -0.0f, 3, true, false, true);
   check_half_rounding(nir_op_fmul, 0x1.ff8p-15f, 0x1.004p0f, true, true, false);
   check_half_rounding(nir_op_fmul, 0x1.ff8p-15f, 0x1.004p0f, false, true, true);
   check_half_rounding(nir_op_fmul, 0x1p-24f, 1, false, true, true);
   check_half_rounding(nir_op_fmul, 65504, 3, true, false, true);
   check_half_rounding(nir_op_fadd, INFINITY, -INFINITY, true, true, true);
   check_half_rounding(nir_op_fadd, NAN, 1, true, true, true);
   check_vote_joins(false, false);
   check_vote_joins(true, false);
   check_vote_joins(false, true);
   check_vector_bounds(true, 16, true);
   check_vector_bounds(false, 16, true);
   check_vector_bounds(true, 12, true);
   check_vector_bounds(true, 16, false);
   check_first_word(true, true, 4, false);
   check_first_word(true, true, 4, true);
   check_first_word(true, true, 8, false);
   check_first_word(false, true, 4, false);
   check_first_word(true, false, 4, true);
   check_middle_word(1, true, false);
   check_middle_word(2, true, false);
   check_middle_word(1, false, false);
   check_middle_word(1, true, true);
   check_writer_span();
   check_coordinates();
   check_offset_select();
   for (enum export_case kind = MATCH_EXPORTS; kind <= EXPORT_CARRY; ++kind) {
      check_exports(kind, false, false);
      check_exports(kind, false, true);
      check_exports(kind, true, false);
      check_exports(kind, true, true);
   }
   for (enum remainder_case kind = SAME_NEST; kind <= OTHER_BACKEDGE; ++kind)
      check_remainder(kind);
   for (unsigned fault = 0; fault <= 9; ++fault)
      check_output_merge(fault);
   for (enum root_case kind = STATIC_ROOT; kind <= EXCESS_WORD; ++kind)
      check_root(kind);
   for (unsigned axis = 0; axis < 3; ++axis) {
      for (unsigned n = 1; n <= 12; ++n)
         for (unsigned i = 0; i < n; ++i)
            check_grid(axis, n, i, 0);
      for (unsigned mismatch = 1; mismatch <= 3; ++mismatch)
         check_grid(axis, 4, 3, mismatch);
   }
   for (enum payload_case kind = PACK_PAYLOAD; kind <= SHORT_RECORD; ++kind)
      for (unsigned size = 32; size <= 1024; size *= 2)
         check_payload(kind, size);
   for (enum word_arm kind = WORD_THEN; kind <= NO_BRANCH; ++kind)
      check_branch_word(kind);
   for (unsigned i = 0; i < 3; ++i) {
      check_tap_offsets(true, false, i);
      check_tap_offsets(false, false, i);
      check_tap_offsets(true, true, i);
      check_tap_offsets(false, true, i);
   }
   for (enum tap_pair kind = SAME_TAP_PAIR; kind <= UNCACHED_PAIR; ++kind)
      check_tap_pair(kind);
   for (enum early_case kind = EARLY; kind <= EARLY_NO_VIEW; ++kind)
      check_early(kind);
   for (enum branch_tap_case kind = TAP_TABLE; kind <= TAP_SMALL; ++kind)
      check_branch_tap(kind);
   check_subtract(3, false, false);
   check_subtract(0x80005555, false, false);
   check_subtract(3, true, false);
   check_subtract(3, false, true);
   check_clamp(0x437f0000, 0x437fffff, true, true, true);
   check_clamp(0x4f7fffff, 0x4f7fffff, true, true, true);
   check_clamp(0x437f0000, 0x437effff, true, true, false);
   check_clamp(0x437f0000, 0x437fffff, false, true, false);
   check_clamp(0x437f0000, 0x437fffff, true, false, false);
   check_clamp(0x437f0000, 0x4f800000, true, true, false);
   check_clamp(0x7fc00000, 0x7fc00000, true, true, false);
   for (enum fill kind = DISJOINT; kind <= WRAP; ++kind)
      check_fill(kind);
   check_bound(1024, 8, false, true);
   check_bound(1025, 8, false, false);
   check_bound(1024, 9, false, false);
   check_bound(1024, 8, true, false);
   check_private(2, 65535, nir_op_ieq, 2);
   check_private(4, 65535, nir_op_ieq, 4);
   check_private(4, 3, nir_op_ieq, 16);
   check_private(4, 13, nir_op_ieq, 16);
   check_private(2, 65535, nir_op_uge, 2);
   check_private(4, 3, nir_op_uge, 16);
   check_private(0, 65535, nir_op_uge, 16);
   check_private(2, 65535, nir_op_ult, 16);
   check_chain(512, true);
   check_chain(511, false);
   check_tile_vectors(8, 4, false, 8, 2);
   check_tile_vectors(8, 32, false, 8, 8);
   check_tile_vectors(4, 4, true, 4, 4);
   check_tile_vectors(4, 4, false, 2, 2);
   for (enum active_case kind = EQUAL; kind <= WRONG_GUARD; ++kind)
      check_active(kind);
   for (enum frame_case kind = OFFSET; kind <= TAIL; ++kind)
      check_frame(kind);
   for (enum join_case kind = STRAIGHT_JOIN; kind <= NO_FIRST; ++kind)
      check_joins(kind);
   for (enum count_case kind = BINARY_SCAN; kind <= HALF_WAVE; ++kind)
      for (unsigned size = 32; size <= 1024; size *= 2)
         check_counts(kind, size);
   for (enum exchange_case kind = SUM; kind <= UNALIGNED; ++kind)
      check_exchange(kind);
   check_guarded_store(256, true, true);
   check_guarded_store(252, true, false);
   check_guarded_store(32768, true, false);
   check_guarded_store(256, false, false);
   for (enum feedback kind = MASKED; kind <= INVERTED; ++kind)
      check_feedback(kind);
   for (unsigned k = 0; k <= 1; ++k) {
      uint64_t limit = UINT32_MAX - (k ? 63u : 0u);
      check_induction(k, 0, limit, false, true);
      check_induction(k, UINT32_MAX, 16, false, true);
      check_induction(k, UINT64_C(1) << 32, 16, false, false);
      check_induction(k, 0, limit + 1, false, false);
      check_induction(k, 0, 16, true, false);
   }
   for (enum trip_case kind = SHORT_TRIP; kind <= EXTRA_BREAK; ++kind)
      check_trips(kind);
   check_rejoin(true, true);
   check_rejoin(false, true);
   check_rejoin(true, false);
   for (enum completion_case kind = PARTITION; kind <= LITERAL_ONE; ++kind)
      check_completion(kind);
   for (enum empty_case kind = EMPTY_MASK; kind <= LATE_EXIT; ++kind)
      check_empty_vote(kind);
   for (enum vote_case kind = DEDICATED; kind <= INTERPOSED; ++kind)
      for (unsigned size = 32; size <= 512; size += 32)
         check_vote(kind, size, kind == NO_SPACE ? 1024 : 128);
   const unsigned vote_sizes[] = {1152, 4088, 4100, 7680, 8184, 8196, 10752, 32760};
   for (unsigned i = 0; i < ARRAY_SIZE(vote_sizes); ++i)
      check_vote(VISIBLE, 128, vote_sizes[i]);
   for (unsigned n = 2; n <= 5; ++n)
      for (unsigned x = 0; x <= n; ++x)
         for (unsigned y = 0; y <= n; ++y) {
            check_private_select(n, x, y, false);
            check_private_select(n, x, y, true);
         }
   for (enum window_case kind = WINDOWS; kind <= NO_REGS; ++kind)
      check_windows(kind);
   check_pack(64, 384, true, false, true);
   check_pack(65, 384, true, false, false);
   check_pack(46, 384, true, false, false);
   check_pack(64, 384, false, false, false);
   check_pack(64, 384, true, true, false);
   check_pack(64, 768, true, false, false);
   check_record_offset(2, ~2u, 20, 8352, 8, false, true);
   check_record_offset(2, ~2u, 20, 8347, 8, false, false);
   check_record_offset(2, ~4u, 20, 8352, 8, false, false);
   check_record_offset(2, ~2u, 20, 8352, 8, true, false);
   check_record_offset(1023, ~1023u, 4, 16384, 0, false, true);
   check_record_offset(1023, ~1023u, 4, 16384, 4, false, false);
   check_record_offset(2048, ~2048u, 0x80000000u, 16384, 4, false, false);
   for (enum record_case kind = DENSE; kind <= SHORT_GROUP; ++kind)
      for (unsigned size = 32; size <= 1024; size *= 2)
         check_record(kind, size);
   for (enum option_case kind = DUPLICATE_OPTION; kind <= OPTION_UBO; ++kind)
      check_options(kind);
   for (enum tap_case kind = PACKED_BYTE; kind <= WIDE_TAP; ++kind)
      check_tap(kind);
   for (enum component_case kind = REUSE; kind <= NONDOMINATING; ++kind)
      check_component(kind);
   for (enum parameter_case kind = SAME_WORD; kind <= VARIABLE_WORD; ++kind)
      for (unsigned n = 1; n <= 4; ++n)
         check_parameter(kind, n);
   for (enum read_case kind = FULL; kind <= INTERVENING; ++kind)
      check_read(kind);
   for (unsigned w = 2; w <= 4; ++w)
      for (unsigned s = 0; s < 32; ++s)
         for (unsigned t = 0; t < 32; ++t)
            check_alignment(w, s, t);
   for (unsigned w = 1; w <= 16; ++w) {
      check_span(w, 0, true, false);
      check_span(w, 0, false, true);
      for (unsigned k = 0; k < 20; ++k) {
         check_span(w, k, false, false);
         check_span(w, UINT32_MAX - k, false, false);
      }
   }
   check_saturation(true, 0x7f800000);
   check_saturation(true, 0x3f800000);
   check_saturation(false, 0x7f800000);
   for (enum copy_case k = COPY_RECT; k <= COPY_BASE; ++k)
      check_copy(k, 16, 16, k == COPY_RECT);
   check_copy(COPY_RECT, 4, 8, false);
   check_copy(COPY_RECT, 4, 32, false);
   check_copy(COPY_RECT, 8, 32, true);
   check_copy(COPY_RECT, 16, 32, true);
   for (unsigned i = 0; i <= 16; ++i) {
      check_global(i, false);
      check_global(i, true);
   }
   for (unsigned i = 0; i < 4; ++i) {
      check_narrow(0, 4, i);
      check_narrow(1, 4, i);
      check_narrow(0, 3, i);
   }
   check_modular(3, 2, 65535, true);
   check_modular(16, 2, 65535, false);
   check_modular(3, 16, 65535, false);
   check_modular(3, 2, 255, false);
   check_coop_ballot_words();
   /* rows A, rows B, 64-bit counters, ballot rank, hoisted guard, tail barrier */
   const struct coop_shape coop_shapes[] = {
      {16, 16, false, false, true, true},
      {16, 16, true, true, true, false},
      {32, 32, true, true, true, true},
      {64, 16, true, true, true, false},
      {64, 32, true, true, true, true},
      {16, 32, false, true, false, false},
   };
   for (unsigned i = 0; i < ARRAY_SIZE(coop_shapes); ++i)
      check_coop(&coop_shapes[i], COOP_OK, true);
   check_coop(&coop_shapes[1], COOP_PARTIAL, true);
   check_coop(&coop_shapes[0], COOP_LANE_ADDRESS, false);
   check_coop(&coop_shapes[1], COOP_LIVE_OUT, false);
   check_coop(&coop_shapes[1], COOP_LOAD_SHARED, false);
   check_coop(&coop_shapes[1], COOP_NO_BARRIER, false);
   check_coop(&coop_shapes[0], COOP_DUPLICATE, false);
   check_coop(&coop_shapes[0], COOP_MISSING, false);
   check_coop(&(struct coop_shape){20, 16, true, true, true, true}, COOP_RAGGED_ROWS, false);
   check_coop(&coop_shapes[1], COOP_OVERLAP, false);
   glsl_type_singleton_decref();
   puts("Shared fill, bounds, cooperative tile fill and private array proofs passed");
   return 0;
}
