/* SPDX-License-Identifier: MIT */
/* Host check of the A830 GEMM builder (gemm_a830.h): a SIMT interpreter runs
 * the NIR it emits over the whole dispatch grid and every output cell is
 * compared with a CPU reference that applies the same K-ordered fused
 * multiply-add accumulation. The interpreter also checks that no thread reads
 * outside an operand buffer, that no cell outside M x N is written, and that
 * threadgroup memory is never read or written across threads without a
 * barrier in between. */
#include "gemm_a830.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%d: %s\n", __LINE__, #test); abort(); } } while (0)

enum { MAX_THREADS = 256, MAX_VARS = 64, SHARED_WORDS = PIANO_GEMM_MAX_SHARED / 4 };

struct value { uint32_t c[4]; };

struct buffer {
   uint32_t *word;
   unsigned words;
};

struct sim {
   nir_function_impl *impl;
   unsigned threads, group[3];
   struct value *ssa[MAX_THREADS];
   uint32_t var[MAX_THREADS][MAX_VARS];
   const nir_variable *vars[MAX_VARS];
   unsigned var_count;
   const nir_block *prev[MAX_THREADS];
   bool broken[MAX_THREADS];
   struct buffer slot[32];
   /* Threadgroup memory and its race detector: the epoch counts barriers. */
   uint32_t shared[SHARED_WORDS];
   int writer[SHARED_WORDS], reader[SHARED_WORDS];
   unsigned write_epoch[SHARED_WORDS], read_epoch[SHARED_WORDS];
   unsigned epoch;
   unsigned barriers, loads, stores;
};

static float
as_float(uint32_t bits)
{
   float f;
   memcpy(&f, &bits, 4);
   return f;
}

static uint32_t
as_bits(float f)
{
   uint32_t bits;
   memcpy(&bits, &f, 4);
   return bits;
}

static unsigned
var_slot(struct sim *s, const nir_variable *var)
{
   for (unsigned i = 0; i < s->var_count; ++i)
      if (s->vars[i] == var)
         return i;
   CHECK(s->var_count < MAX_VARS);
   s->vars[s->var_count] = var;
   return s->var_count++;
}

static uint32_t
src_comp(struct sim *s, unsigned t, const nir_alu_instr *alu, unsigned src, unsigned comp)
{
   const nir_alu_src *a = &alu->src[src];
   return s->ssa[t][a->src.ssa->index].c[a->swizzle[comp]];
}

static uint32_t
eval_alu(struct sim *s, unsigned t, const nir_alu_instr *alu, unsigned comp)
{
   const uint32_t a = src_comp(s, t, alu, 0, comp);
   const uint32_t b = nir_op_infos[alu->op].num_inputs > 1 ? src_comp(s, t, alu, 1, comp) : 0;
   switch (alu->op) {
   case nir_op_mov: return a;
   case nir_op_iadd: return a + b;
   case nir_op_isub: return a - b;
   case nir_op_imul: return a * b;
   case nir_op_ishl: return a << (b & 31);
   case nir_op_ushr: return a >> (b & 31);
   case nir_op_iand: return a & b;
   case nir_op_ior: return a | b;
   case nir_op_ult: return a < b;
   case nir_op_uge: return a >= b;
   case nir_op_udiv: return a / b;
   case nir_op_umod: return a % b;
   case nir_op_ineg: return -a;
   case nir_op_inot: return ~a;
   case nir_op_bcsel: return a ? b : src_comp(s, t, alu, 2, comp);
   case nir_op_ffma:
   case nir_op_fmad:
      return as_bits(fmaf(as_float(a), as_float(b), as_float(src_comp(s, t, alu, 2, comp))));
   case nir_op_vec2: case nir_op_vec3: case nir_op_vec4:
      return s->ssa[t][alu->src[comp].src.ssa->index].c[alu->src[comp].swizzle[0]];
   default:
      fprintf(stderr, "unhandled op %s\n", nir_op_infos[alu->op].name);
      abort();
   }
}

static void
shared_access(struct sim *s, unsigned t, unsigned word, bool write)
{
   CHECK(word < SHARED_WORDS);
   const unsigned e = s->epoch + 1;
   const bool written = s->write_epoch[word] == e, read = s->read_epoch[word] == e;
   /* Another thread's access since the last barrier is a race. */
   if (written)
      CHECK(s->writer[word] == (int)t);
   if (write) {
      if (read)
         CHECK(s->reader[word] == (int)t);
      s->write_epoch[word] = e;
      s->writer[word] = t;
   } else if (read) {
      if (s->reader[word] != (int)t)
         s->reader[word] = -2; /* several readers */
   } else {
      s->read_epoch[word] = e;
      s->reader[word] = t;
   }
}

static void
exec_intrinsic(struct sim *s, unsigned t, const nir_intrinsic_instr *intr, struct value *out)
{
   const unsigned srcs = nir_intrinsic_infos[intr->intrinsic].num_srcs;
   const struct value *src0 = srcs ? &s->ssa[t][intr->src[0].ssa->index] : NULL;
   switch (intr->intrinsic) {
   case nir_intrinsic_load_workgroup_id:
      out->c[0] = s->group[0], out->c[1] = s->group[1], out->c[2] = s->group[2];
      return;
   case nir_intrinsic_load_base_workgroup_id:
      out->c[0] = out->c[1] = out->c[2] = 0;
      return;
   case nir_intrinsic_load_local_invocation_index:
      out->c[0] = t;
      return;
   case nir_intrinsic_load_ssbo: {
      const unsigned slot = src0->c[0];
      CHECK(slot < 32 && s->slot[slot].word && !nir_intrinsic_offset_shift(intr));
      const uint32_t byte = s->ssa[t][intr->src[1].ssa->index].c[0];
      CHECK(byte % 4 == 0 && byte / 4 < s->slot[slot].words && intr->def.num_components == 1);
      out->c[0] = s->slot[slot].word[byte / 4];
      s->loads++;
      return;
   }
   case nir_intrinsic_store_ssbo: {
      const unsigned slot = s->ssa[t][intr->src[1].ssa->index].c[0];
      CHECK(slot == 27 && s->slot[slot].word && !nir_intrinsic_offset_shift(intr));
      const uint32_t byte = s->ssa[t][intr->src[2].ssa->index].c[0];
      CHECK(byte % 4 == 0 && byte / 4 < s->slot[slot].words && nir_intrinsic_write_mask(intr) == 1);
      s->slot[slot].word[byte / 4] = src0->c[0];
      s->stores++;
      return;
   }
   case nir_intrinsic_load_shared: {
      const uint32_t byte = src0->c[0];
      CHECK(byte % nir_intrinsic_align_mul(intr) == 0);
      for (unsigned i = 0; i < intr->def.num_components; ++i) {
         shared_access(s, t, byte / 4 + i, false);
         out->c[i] = s->shared[byte / 4 + i];
      }
      return;
   }
   case nir_intrinsic_store_shared: {
      const uint32_t byte = s->ssa[t][intr->src[1].ssa->index].c[0];
      CHECK(byte % 4 == 0 && nir_intrinsic_write_mask(intr) == 1);
      shared_access(s, t, byte / 4, true);
      s->shared[byte / 4] = src0->c[0];
      return;
   }
   case nir_intrinsic_load_deref: {
      const nir_deref_instr *d = nir_src_as_deref(intr->src[0]);
      CHECK(d->deref_type == nir_deref_type_var);
      out->c[0] = s->var[t][var_slot(s, d->var)];
      return;
   }
   case nir_intrinsic_store_deref: {
      const nir_deref_instr *d = nir_src_as_deref(intr->src[0]);
      CHECK(d->deref_type == nir_deref_type_var && nir_intrinsic_write_mask(intr) == 1);
      s->var[t][var_slot(s, d->var)] = s->ssa[t][intr->src[1].ssa->index].c[0];
      return;
   }
   default:
      fprintf(stderr, "unhandled intrinsic %s\n", nir_intrinsic_infos[intr->intrinsic].name);
      abort();
   }
}

static void exec_cf(struct sim *s, struct exec_list *list, const bool *mask);

static void
exec_block(struct sim *s, const nir_block *block, const bool *mask)
{
   bool live[MAX_THREADS];
   unsigned n = 0;
   for (unsigned t = 0; t < s->threads; ++t)
      n += live[t] = mask[t] && !s->broken[t];
   if (!n)
      return;
   /* Phis read their value from the block each thread came from. */
   struct value moved[MAX_THREADS];
   nir_foreach_phi(phi, (nir_block *)block) {
      for (unsigned t = 0; t < s->threads; ++t) {
         if (!live[t])
            continue;
         bool found = false;
         nir_foreach_phi_src(src, phi) {
            if (src->pred == s->prev[t]) {
               moved[t] = s->ssa[t][src->src.ssa->index];
               found = true;
            }
         }
         CHECK(found);
      }
      for (unsigned t = 0; t < s->threads; ++t)
         if (live[t])
            s->ssa[t][phi->def.index] = moved[t];
   }
   nir_foreach_instr(instr, (nir_block *)block) {
      switch (instr->type) {
      case nir_instr_type_phi:
      case nir_instr_type_deref:
         break;
      case nir_instr_type_load_const: {
         const nir_load_const_instr *lc = nir_instr_as_load_const(instr);
         for (unsigned t = 0; t < s->threads; ++t)
            for (unsigned i = 0; i < lc->def.num_components; ++i)
               s->ssa[t][lc->def.index].c[i] = lc->def.bit_size == 1 ? lc->value[i].b : lc->value[i].u32;
         break;
      }
      case nir_instr_type_alu: {
         const nir_alu_instr *alu = nir_instr_as_alu(instr);
         for (unsigned t = 0; t < s->threads; ++t) {
            if (!live[t])
               continue;
            struct value v = {{0}};
            for (unsigned i = 0; i < alu->def.num_components; ++i)
               v.c[i] = eval_alu(s, t, alu, i);
            s->ssa[t][alu->def.index] = v;
         }
         break;
      }
      case nir_instr_type_intrinsic: {
         const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic == nir_intrinsic_barrier) {
            /* All threads of the group must arrive together. */
            CHECK(n == s->threads);
            s->epoch++;
            s->barriers++;
            break;
         }
         for (unsigned t = 0; t < s->threads; ++t) {
            struct value out = {{0}};
            if (!live[t])
               continue;
            exec_intrinsic(s, t, intr, &out);
            if (nir_intrinsic_infos[intr->intrinsic].has_dest)
               s->ssa[t][intr->def.index] = out;
         }
         break;
      }
      case nir_instr_type_jump:
         CHECK(nir_instr_as_jump(instr)->type == nir_jump_break);
         for (unsigned t = 0; t < s->threads; ++t)
            if (live[t])
               s->broken[t] = true;
         break;
      default:
         fprintf(stderr, "unhandled instruction type %d\n", instr->type);
         abort();
      }
   }
   for (unsigned t = 0; t < s->threads; ++t)
      if (live[t])
         s->prev[t] = block;
}

static void
exec_cf(struct sim *s, struct exec_list *list, const bool *mask)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      switch (node->type) {
      case nir_cf_node_block:
         exec_block(s, nir_cf_node_as_block(node), mask);
         break;
      case nir_cf_node_if: {
         const nir_if *branch = nir_cf_node_as_if(node);
         bool yes[MAX_THREADS], no[MAX_THREADS];
         for (unsigned t = 0; t < s->threads; ++t) {
            const bool on = mask[t] && !s->broken[t];
            const bool cond = s->ssa[t][branch->condition.ssa->index].c[0] != 0;
            yes[t] = on && cond;
            no[t] = on && !cond;
         }
         exec_cf(s, (struct exec_list *)&branch->then_list, yes);
         exec_cf(s, (struct exec_list *)&branch->else_list, no);
         break;
      }
      case nir_cf_node_loop: {
         nir_loop *loop = nir_cf_node_as_loop(node);
         /* Threads broken out of an outer loop stay out; inner breaks end here. */
         bool outer[MAX_THREADS], entered[MAX_THREADS];
         memcpy(outer, s->broken, sizeof(outer));
         for (unsigned t = 0; t < s->threads; ++t)
            entered[t] = mask[t] && !s->broken[t];
         bool again = true;
         for (unsigned t = 0; t < s->threads; ++t)
            s->broken[t] = !entered[t];
         for (unsigned guard = 0; again && guard < (1u << 20); ++guard) {
            exec_cf(s, &loop->body, entered);
            again = false;
            for (unsigned t = 0; t < s->threads; ++t)
               again |= entered[t] && !s->broken[t];
         }
         CHECK(!again);
         memcpy(s->broken, outer, sizeof(outer));
         break;
      }
      default:
         abort();
      }
   }
}

/* ------------------------------------------------------------- the check --- */
struct problem {
   unsigned m, n, k, batches;
   unsigned ld_a, ld_b, ld_c; /* row strides in words, at least the row length */
   unsigned pad_a, pad_b, pad_c; /* extra words between batches */
};

static float
unit_value(uint32_t *state)
{
   *state = *state * 1664525u + 1013904223u;
   return (float)((int32_t)(*state >> 8) % 2001 - 1000) / 1000.0f; /* [-1, 1] */
}

struct outcome {
   unsigned cells, instructions_checked, loads, stores, barriers;
   double max_abs_err, max_rel_err; /* against the double-precision product */
   unsigned bit_exact; /* cells equal to the K-ordered fmaf reference */
};

static void
run(const struct nir_shader_compiler_options *options, const struct piano_gemm_config *cfg,
    const struct problem *p, bool ssa, struct outcome *out)
{
   nir_shader *nir = piano_gemm_build_form(options, cfg, ssa);
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_index_ssa_defs(impl);
   nir_validate_shader(nir, "gemm test");

   const unsigned words_a = p->batches * (p->m * p->ld_a + p->pad_a);
   const unsigned words_b = p->batches * (p->n * p->ld_b + p->pad_b);
   const unsigned words_c = p->batches * (p->m * p->ld_c + p->pad_c);
   const unsigned batch_a = p->m * p->ld_a + p->pad_a, batch_b = p->n * p->ld_b + p->pad_b,
                  batch_c = p->m * p->ld_c + p->pad_c;
   uint32_t params[18] = {0};
   params[0] = p->n, params[1] = p->m, params[2] = p->k;
   params[4] = 4 * p->ld_b, params[5] = 4 * p->ld_a, params[6] = 4 * p->ld_c;
   params[8] = 4 * batch_b, params[9] = 4 * batch_a, params[10] = 4 * batch_c;
   params[3] = params[7] = 0xdeadbeef; /* unused words must not matter */
   uint32_t *a = calloc(words_a ? words_a : 1, 4), *b = calloc(words_b ? words_b : 1, 4);
   uint32_t *c = malloc(words_c * 4), *want = malloc(words_c * 4);
   CHECK(a && b && c && want);
   uint32_t seed = 12345u + p->m * 31 + p->n * 17 + p->k;
   for (unsigned i = 0; i < words_a; ++i)
      a[i] = as_bits(unit_value(&seed));
   for (unsigned i = 0; i < words_b; ++i)
      b[i] = as_bits(unit_value(&seed));
   /* Every output word starts as a NaN pattern: a cell the shader must not
    * write keeps it exactly. */
   for (unsigned i = 0; i < words_c; ++i)
      c[i] = want[i] = 0x7fc0dead;

   memset(out, 0, sizeof(*out));
   for (unsigned bi = 0; bi < p->batches; ++bi) {
      for (unsigned m = 0; m < p->m; ++m) {
         for (unsigned n = 0; n < p->n; ++n) {
            float acc = 0.0f;
            double exact = 0.0, mag = 0.0;
            for (unsigned k = 0; k < p->k; ++k) {
               const float x = as_float(a[bi * batch_a + m * p->ld_a + k]);
               const float y = as_float(b[bi * batch_b + n * p->ld_b + k]);
               acc = fmaf(x, y, acc);
               exact += (double)x * (double)y;
               mag += fabs((double)x * (double)y);
            }
            want[bi * batch_c + m * p->ld_c + n] = as_bits(acc);
            out->max_abs_err = fmax(out->max_abs_err, fabs(acc - exact));
            if (mag > 0)
               out->max_rel_err = fmax(out->max_rel_err, fabs(acc - exact) / mag);
            out->cells++;
         }
      }
   }

   struct sim *s = calloc(1, sizeof(*s));
   CHECK(s);
   s->impl = impl;
   s->threads = cfg->threads;
   for (unsigned t = 0; t < s->threads; ++t) {
      s->ssa[t] = calloc(impl->ssa_alloc + 1, sizeof(struct value));
      CHECK(s->ssa[t]);
   }
   s->slot[26] = (struct buffer){params, 18};
   s->slot[27] = (struct buffer){c, words_c};
   s->slot[28] = (struct buffer){a, words_a ? words_a : 1};
   s->slot[29] = (struct buffer){b, words_b ? words_b : 1};
   const unsigned gx = (p->n + cfg->tile_n - 1) / cfg->tile_n, gy = (p->m + cfg->tile_m - 1) / cfg->tile_m;
   for (unsigned z = 0; z < p->batches; ++z) {
      for (unsigned y = 0; y < gy; ++y) {
         for (unsigned x = 0; x < gx; ++x) {
            memset(s->prev, 0, sizeof(s->prev));
            memset(s->broken, 0, sizeof(s->broken));
            memset(s->write_epoch, 0, sizeof(s->write_epoch));
            memset(s->read_epoch, 0, sizeof(s->read_epoch));
            s->epoch = 0;
            s->group[0] = x, s->group[1] = y, s->group[2] = z;
            bool all[MAX_THREADS];
            for (unsigned t = 0; t < s->threads; ++t)
               all[t] = true;
            exec_cf(s, &impl->body, all);
         }
      }
   }
   for (unsigned i = 0; i < words_c; ++i) {
      if (c[i] != want[i]) {
         fprintf(stderr, "tile %ux%u/%u m=%u n=%u k=%u: word %u got %08x want %08x\n", cfg->tile_n,
                 cfg->tile_m, cfg->threads, p->m, p->n, p->k, i, c[i], want[i]);
         abort();
      }
      out->bit_exact += c[i] != 0x7fc0dead;
   }
   out->loads = s->loads, out->stores = s->stores, out->barriers = s->barriers;
   for (unsigned t = 0; t < s->threads; ++t)
      free(s->ssa[t]);
   free(s), free(a), free(b), free(c), free(want);
   ralloc_free(nir);
}

int
main(void)
{
   const nir_shader_compiler_options options = {.lower_fdiv = true};
   /* Every tile shape the observed pipelines use, on its thread count. */
   static const unsigned tiles[][3] = {
      {64, 64, 128}, {64, 32, 128}, {32, 64, 128}, {32, 32, 128}, {16, 64, 128},
      {16, 32, 128}, {32, 16, 128}, {16, 16, 128}, {32, 128, 256}, {128, 32, 256}, {64, 64, 256},
   };
   /* Ragged and aligned M, N, K; padded strides and batches. */
   static const struct problem problems[] = {
      {1, 1, 1, 1, 1, 1, 1, 0, 0, 0},
      {7, 5, 3, 1, 3, 3, 5, 0, 0, 0},
      {1, 33, 16, 1, 16, 16, 33, 0, 0, 0},
      {33, 1, 17, 1, 17, 17, 1, 0, 0, 0},
      {63, 65, 31, 1, 31, 31, 65, 0, 0, 0},
      {65, 63, 33, 1, 33, 33, 63, 0, 0, 0},
      {64, 64, 64, 1, 64, 64, 64, 0, 0, 0},
      {100, 77, 33, 1, 40, 36, 80, 0, 0, 0},
      {130, 70, 129, 2, 136, 132, 72, 4, 8, 12},
      {17, 33, 1280, 1, 1280, 1284, 33, 0, 0, 0},
      {257, 65, 80, 1, 80, 80, 65, 0, 0, 0},
      {48, 128, 16, 3, 16, 16, 128, 0, 0, 0},
   };
   unsigned runs = 0, cells = 0;
   double worst_abs = 0, worst_rel = 0;
   for (unsigned ti = 0; ti < ARRAY_SIZE(tiles); ++ti) {
      struct piano_gemm_config cfg;
      CHECK(piano_gemm_configure(tiles[ti][0], tiles[ti][1], tiles[ti][2], &cfg));
      CHECK(cfg.rows * cfg.cols * cfg.threads == cfg.tile_m * cfg.tile_n);
      for (unsigned pi = 0; pi < ARRAY_SIZE(problems); ++pi) {
         const struct problem *p = &problems[pi];
         /* The big K and the 257-row problems run on two tiles; the interpreter is slow. */
         if ((p->k > 200 || p->m > 200) && ti != 0 && ti != 8)
            continue;
         struct outcome out;
         run(&options, &cfg, p, ti % 3 != 0, &out);
         runs++;
         cells += out.cells;
         worst_abs = fmax(worst_abs, out.max_abs_err);
         worst_rel = fmax(worst_rel, out.max_rel_err);
         /* One staging pass per K tile, two barriers each. */
         CHECK(out.barriers % 2 == 0);
      }
   }
   /* Both forms of the same program: loop-carried locals and SSA phis. */
   static const unsigned both[][3] = {{64, 64, 128}, {32, 128, 256}, {16, 16, 128}};
   for (unsigned ti = 0; ti < ARRAY_SIZE(both); ++ti) {
      struct piano_gemm_config cfg;
      CHECK(piano_gemm_configure(both[ti][0], both[ti][1], both[ti][2], &cfg));
      for (unsigned ssa = 0; ssa < 2; ++ssa) {
         struct outcome out;
         run(&options, &cfg, &problems[8], ssa, &out);
         runs++;
         cells += out.cells;
      }
   }
   /* Configurations the replacement must refuse. */
   struct piano_gemm_config none;
   CHECK(!piano_gemm_configure(64, 64, 64, &none));   /* thread count */
   CHECK(!piano_gemm_configure(48, 64, 128, &none));  /* not a power of two */
   CHECK(!piano_gemm_configure(8, 64, 128, &none));   /* narrower than observed */
   CHECK(!piano_gemm_configure(256, 64, 256, &none)); /* wider than observed */
   CHECK(!piano_gemm_configure(64, 64, 512, &none));
   printf("gemm builder: %u dispatches, %u cells bit-exact against the K-ordered fmaf reference,"
          " max |err| %.3g (relative to sum|a*b| %.3g) vs the double product\n", runs, cells, worst_abs,
          worst_rel);
   CHECK(worst_rel < 1e-6);
   return 0;
}
