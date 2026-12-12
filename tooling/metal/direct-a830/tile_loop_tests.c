/* SPDX-License-Identifier: MIT */
#include "tile_loops.h"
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
   nir_def_init(&phi->instr, &phi->def, 1, 32);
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

int main(void)
{
   glsl_type_singleton_init_or_ref();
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
   glsl_type_singleton_decref();
   puts("Shared fill, bounds and private array proofs passed");
   return 0;
}
