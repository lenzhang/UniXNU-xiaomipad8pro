/* SPDX-License-Identifier: MIT */
/* What the products of an unrolled tile rest on: the count of a loop only running it tells (tile_trips.h),
 * exchanges read once (tile_shuffle.h) and checks every thread agrees on (tile_lanes.h). */
#include "tile_trips.h"
#include "tile_shuffle.h"
#include "tile_lanes.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%d: %s\n", __LINE__, #test); abort(); } } while (0)

static nir_builder
fixture(unsigned threads)
{
   static const nir_shader_compiler_options options = {0};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "turns");
   b.shader->info.workgroup_size_variable = false;
   b.shader->info.workgroup_size[0] = threads;
   b.shader->info.workgroup_size[1] = b.shader->info.workgroup_size[2] = 1;
   b.shader->info.shared_size = 4096;
   return b;
}

static unsigned
count(nir_shader *nir, nir_intrinsic_op op)
{
   unsigned n = 0;
   nir_foreach_block(block, nir_shader_get_entrypoint(nir))
      nir_foreach_instr(instr, block)
         n += instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == op;
   return n;
}

static unsigned
loops(struct exec_list *list)
{
   unsigned n = 0;
   foreach_list_typed(nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_loop)
         n += 1 + loops(&nir_cf_node_as_loop(node)->body);
      else if (node->type == nir_cf_node_if)
         n += loops(&nir_cf_node_as_if(node)->then_list) + loops(&nir_cf_node_as_if(node)->else_list);
   }
   return n;
}

enum turns {
   MASKED,    /* (i + step) & 0xffff */
   EXTENDED,  /* (i << 16) + (step << 16) >> 16, signed */
   INVERTED,  /* the loop goes on where the test holds */
   WRAPS,     /* leaves only once the short has wrapped */
   UNASKED,   /* nobody asked */
   START,     /* starts at the thread's number */
   STEP,      /* steps by the thread's number */
   TWO_EXITS, /* a second way out, by the thread's number */
   ENDLESS,   /* never leaves */
   LONG,      /* more turns than a tile has */
};

/* for (short i = 0; i < limit; i += step) store(i): the turns it takes, and what each stores. */
static void
check_turns(enum turns kind, unsigned step, unsigned limit, bool counts)
{
   nir_builder b = fixture(8);
   nir_def *thread = nir_load_local_invocation_index(&b);
   nir_def *start = kind == START ? thread : nir_imm_int(&b, kind == WRAPS ? 0xfff0 : 0);
   nir_def *by = kind == STEP ? thread : nir_imm_int(&b, step);
   nir_loop *loop = nir_push_loop(&b);
   loop->control = kind == UNASKED ? nir_loop_control_none : nir_loop_control_unroll;
   nir_phi_instr *phi = nir_phi_instr_create(b.shader);
   nir_def_init(&phi->instr, &phi->def, 1, 32);
   nir_phi_instr_add_src(phi, nir_loop_predecessor_block(loop), start);
   nir_def *i = &phi->def;
   nir_def *done = kind == ENDLESS ? nir_ieq_imm(&b, i, 1) : kind == WRAPS ? nir_ieq_imm(&b, i, limit) :
                   nir_ige_imm(&b, i, limit);
   if (kind == INVERTED) {
      nir_if *more = nir_push_if(&b, nir_inot(&b, done));
      nir_push_else(&b, more);
      nir_jump(&b, nir_jump_break);
      nir_pop_if(&b, more);
   } else {
      nir_break_if(&b, done);
   }
   if (kind == TWO_EXITS)
      nir_break_if(&b, nir_ieq(&b, i, thread));
   nir_store_shared(&b, i, nir_ishl_imm(&b, nir_iand_imm(&b, i, 255), 2), .align_mul = 4);
   nir_def *next = kind == EXTENDED ? nir_ishr_imm(&b, nir_iadd(&b, nir_ishl_imm(&b, i, 16), nir_ishl_imm(&b, by, 16)), 16) :
                   nir_iand_imm(&b, nir_iadd(&b, i, by), 0xffff);
   nir_phi_instr_add_src(phi, nir_loop_last_block(loop), next);
   b.cursor = nir_before_block(nir_loop_first_block(loop));
   nir_builder_instr_insert(&b, &phi->instr);
   nir_pop_loop(&b, loop);
   nir_validate_shader(b.shader, "built");

   bool steps;
   CHECK(count_tile_turns(b.shader, false, &steps) == counts && !steps);
   nir_validate_shader(b.shader, "counted");
   /* What it is for: NIR unrolls it, and the turns that stay are the loop's own. */
   for (unsigned round = 0; round < 8; ++round) {
      nir_opt_loop_unroll(b.shader);
      nir_opt_constant_folding(b.shader);
      nir_opt_copy_prop(b.shader);
      nir_opt_dce(b.shader);
      nir_opt_dead_cf(b.shader);
   }
   CHECK(loops(&b.impl->body) == (counts ? 0 : 1));
   if (counts) {
      unsigned at = kind == WRAPS ? 0xfff0 : 0, stores = 0;
      nir_foreach_block(block, b.impl)
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic ||
                nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_store_shared)
               continue;
            CHECK(nir_src_as_uint(nir_instr_as_intrinsic(instr)->src[0]) == at);
            at = (at + step) & 0xffff;
            ++stores;
         }
      CHECK(at == (kind == WRAPS ? limit : DIV_ROUND_UP(limit, step) * step) && stores);
   }
   ralloc_free(b.shader);
}

/* `depth` loops of 4 turns inside one another, the innermost storing. */
static void
nest(nir_builder *b, unsigned depth, nir_def *at)
{
   if (!depth) {
      nir_store_shared(b, at, nir_ishl_imm(b, at, 2), .align_mul = 4);
      return;
   }
   nir_def *start = nir_imm_int(b, 0);
   nir_loop *loop = nir_push_loop(b);
   loop->control = nir_loop_control_unroll;
   nir_phi_instr *phi = nir_phi_instr_create(b->shader);
   nir_def_init(&phi->instr, &phi->def, 1, 32);
   nir_phi_instr_add_src(phi, nir_loop_predecessor_block(loop), start);
   nir_break_if(b, nir_ige_imm(b, &phi->def, 4));
   nest(b, depth - 1, nir_iadd(b, nir_ishl_imm(b, at, 2), &phi->def));
   nir_phi_instr_add_src(phi, nir_loop_last_block(loop), nir_iand_imm(b, nir_iadd_imm(b, &phi->def, 1), 0xffff));
   b->cursor = nir_before_block(nir_loop_first_block(loop));
   nir_builder_instr_insert(b, &phi->instr);
   nir_pop_loop(b, loop);
}

/* A loop over tiles is told from a tile's own rows and columns, and stays one where that is asked. */
static void
check_steps(unsigned depth, bool keep)
{
   nir_builder b = fixture(8);
   nest(&b, depth, nir_imm_int(&b, 0));
   bool steps;
   CHECK(count_tile_turns(b.shader, keep, &steps));
   nir_validate_shader(b.shader, "nest");
   CHECK(steps == (depth > 2));
   for (unsigned round = 0; round < 24; ++round) {
      nir_opt_loop_unroll(b.shader);
      nir_opt_constant_folding(b.shader);
      nir_opt_copy_prop(b.shader);
      nir_opt_dce(b.shader);
      nir_opt_dead_cf(b.shader);
   }
   CHECK(loops(&b.impl->body) == (keep && steps ? depth - 2 : 0));
   CHECK(count(b.shader, nir_intrinsic_store_shared) == 1u << 2 * (keep && steps ? 2 : depth));
   ralloc_free(b.shader);
}

/* One exchange for equal ones of a block; none across blocks, distances or values. */
static void
check_moves(void)
{
   nir_builder b = fixture(64);
   nir_def *x = nir_load_local_invocation_index(&b), *y = nir_ineg(&b, x), *zero = nir_imm_int(&b, 0);
   nir_def *distance = nir_iand_imm(&b, x, 1);
   nir_def *read[8] = {
      nir_shuffle_xor(&b, x, nir_imm_int(&b, 2)), nir_shuffle_xor(&b, x, nir_imm_int(&b, 2)),
      nir_shuffle_xor(&b, x, nir_imm_int(&b, 4)), nir_shuffle_xor(&b, y, nir_imm_int(&b, 2)),
      nir_shuffle_xor(&b, x, distance), nir_shuffle_xor(&b, x, distance),
   };
   nir_if *some = nir_push_if(&b, nir_ilt_imm(&b, x, 5));
   nir_def *inside = nir_shuffle_xor(&b, x, nir_imm_int(&b, 2));
   nir_store_shared(&b, inside, zero, .align_mul = 4);
   nir_pop_if(&b, some);
   for (unsigned i = 0; i < 6; ++i)
      nir_store_shared(&b, read[i], nir_imm_int(&b, 4 * i), .align_mul = 4);
   CHECK(share_lane_moves(b.shader));
   nir_opt_dce(b.shader);
   nir_validate_shader(b.shader, "shared");
   CHECK(count(b.shader, nir_intrinsic_shuffle_xor) == 6);
   CHECK(!share_lane_moves(b.shader));
   nir_foreach_block(block, b.impl)
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic ||
             nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_store_shared)
            continue;
         nir_intrinsic_instr *store = nir_instr_as_intrinsic(instr);
         const unsigned slot = nir_src_as_uint(store->src[1]) / 4;
         nir_def *want = slot == 1 ? read[0] : read[slot];
         CHECK(store->src[0].ssa == want || store->src[0].ssa == inside);
      }
   ralloc_free(b.shader);
}

enum place {
   WAVE,    /* by the wave's number, size and lane */
   LOCAL,   /* by the thread's place in the threadgroup */
   MIXED,   /* by both: which lane has which place is not known here */
   GROUP,   /* by the threadgroup's place in the grid */
   LOADED,  /* by a word of memory */
   VARIABLE /* the size of the threadgroup is not known */
};

/* if (last >= f(thread)) store: MLX's place of a thread's cells, (thread / 4 * 80 + thread % 4 * 16) + base,
 * by way of a condition that settles first. The check goes only where no thread fails it. */
static void
check_place(enum place kind, unsigned threads, unsigned last, bool settles)
{
   nir_builder b = fixture(threads);
   b.shader->info.workgroup_size_variable = kind == VARIABLE;
   nir_def *lane = nir_load_subgroup_invocation(&b);
   nir_def *thread = nir_iadd(&b, nir_imul(&b, nir_load_subgroup_id(&b), nir_load_subgroup_size(&b)), lane);
   if (kind == LOCAL)
      thread = nir_channel(&b, nir_load_local_invocation_id(&b), 0);
   else if (kind == MIXED)
      thread = nir_iadd(&b, nir_iand_imm(&b, nir_load_local_invocation_index(&b), ~63u), lane);
   else if (kind == GROUP)
      thread = nir_iadd(&b, thread, nir_channel(&b, nir_load_workgroup_id(&b), 0));
   else if (kind == LOADED)
      thread = nir_iadd(&b, thread, nir_load_shared(&b, 1, 32, nir_imm_int(&b, 0), .align_mul = 4));
   nir_def *place = nir_ishr_imm(&b, nir_ishl_imm(&b, thread, 16), 16);
   nir_def *down = nir_bcsel(&b, nir_ilt_imm(&b, place, 0), nir_iadd_imm(&b, place, 3), place);
   nir_def *column = nir_isub(&b, place, nir_iand_imm(&b, down, ~3u));
   nir_def *byte = nir_iadd(&b, nir_imul_imm(&b, nir_ushr_imm(&b, place, 2), 80), nir_imul_imm(&b, column, 16));
   nir_if *inside = nir_push_if(&b, nir_uge(&b, nir_imm_int(&b, last), byte));
   nir_store_shared(&b, thread, byte, .align_mul = 4);
   nir_pop_if(&b, inside);
   settle_thread_checks(b.shader, 64);
   nir_validate_shader(b.shader, "settled");
   CHECK(nir_src_is_const(inside->condition) == settles);
   CHECK(!settles || nir_src_as_bool(inside->condition));
   ralloc_free(b.shader);
}

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   for (unsigned step = 1; step <= 8; step *= 2) {
      check_turns(MASKED, step, 32, true);
      check_turns(EXTENDED, step, 32, true);
      check_turns(INVERTED, step, 32, true);
      check_turns(WRAPS, step, 16, true);
      check_turns(UNASKED, step, 32, false);
      check_turns(START, step, 32, false);
      check_turns(STEP, step, 32, false);
      check_turns(TWO_EXITS, step, 32, false);
   }
   check_turns(MASKED, 3, 32, true);
   check_turns(ENDLESS, 2, 32, false);
   check_turns(LONG, 1, TILE_TURNS + 1, false);
   for (unsigned depth = 1; depth <= 3; ++depth) {
      check_steps(depth, false);
      check_steps(depth, true);
   }
   check_moves();
   /* 128 threads end at row 31, column 3; 96 at row 23, but the second wave's other lanes are counted. */
   const unsigned end = 31 * 80 + 3 * 16;
   check_place(WAVE, 128, end, true);
   check_place(WAVE, 128, end - 1, false);
   check_place(WAVE, 96, end, true);
   check_place(WAVE, 96, end - 1, false);
   check_place(LOCAL, 128, end, true);
   check_place(LOCAL, 128, end - 1, false);
   check_place(LOCAL, 96, 23 * 80 + 48, true);
   check_place(LOCAL, 96, 23 * 80 + 47, false);
   check_place(MIXED, 128, end, false);
   check_place(GROUP, 128, end, false);
   check_place(LOADED, 128, end, false);
   check_place(VARIABLE, 128, end, false);
   check_place(LOCAL, 2048, UINT32_MAX, false);
   glsl_type_singleton_decref();
   puts("Counted turns, shared exchanges and settled checks passed");
   return 0;
}
