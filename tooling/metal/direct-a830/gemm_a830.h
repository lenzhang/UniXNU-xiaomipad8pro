/* SPDX-License-Identifier: MIT */
#pragma once

#include "compiler.h"
#include "nir_builder.h"
#include "util/ralloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A830 FP32 GEMM for the MetalPerformanceShaders matrix-multiply entries.
 *
 * The Metal interface this replaces (public Metal buffer and threadgroup
 * slots; nothing here is derived from any vendor binary):
 *   buffer(26)  constant uint params[]   { N, M, K, -, ldB, ldA, ldC, -,
 *                                          batchB0, batchA0, batchC0, ... }
 *                                           strides in bytes; the shader
 *                                           reads them as stride >> 2 words
 *   buffer(28)  const float A            row-major [batch, M, K]: A[m, k] at
 *                                           (batchA0 >> 2) * batch + m * (ldA >> 2) + k
 *   buffer(29)  const float B            stored as [batch, N, K], so the k
 *                                           axis is contiguous (the "NT"
 *                                           layout the verifier proves):
 *                                           B[n, k] at (batchB0 >> 2) * batch + n * (ldB >> 2) + k
 *   buffer(27)  float C                  row-major [batch, M, N]:
 *                                           C[m, n] at (batchC0 >> 2) * batch + m * (ldC >> 2) + n
 *   threadgroup(0), threadgroup(1)       the two staging tiles (replaced by
 *                                           this shader's own shared tiles)
 *   local = (128|256, 1, 1); one workgroup computes C[m0.., n0..] for
 *   n0 = wg.x * tileN, m0 = wg.y * tileM, batch wg.z.
 *
 * Accumulation: acc = mad(a[m,k], b[n,k], acc) for k = 0, 1, ..., K-1 in
 * increasing order from +0, IEEE binary32 (the mad.f32 of the target: the
 * product may or may not be rounded before the add). That is the straightforward
 * K-ordered loop; against a double-precision product the error is bounded by
 * K * 2^-24 * sum|a*b| (the host test measures about 2e-7 of sum|a*b| with
 * K up to 1280; the fused reference there matches bit for bit).
 * Cells with m >= M or n >= N are never written; A/B words with m >= M, n >= N
 * or k >= K contribute a literal 0.0f (never an out-of-range load times zero).
 */

enum { PIANO_GEMM_K_TILE = 16, PIANO_GEMM_MAX_REG = 8, PIANO_GEMM_MAX_SHARED = 16 * 1024 };

struct piano_gemm_config {
   uint32_t tile_n;  /* columns per workgroup (along wg.x) */
   uint32_t tile_m;  /* rows per workgroup (along wg.y) */
   uint32_t threads; /* local.x */
   uint32_t rows;    /* register rows per thread (rM) */
   uint32_t cols;    /* register columns per thread (rN) */
   uint32_t shared_bytes;
};

/* Column-first register blocking: wide reads along n from the B tile, then as
 * many rows as the tile affords. Every observed MPS tile (16, 32, 64 or 128
 * per side, on 128 or 256 threads) maps exactly onto its thread count. */
static bool
piano_gemm_configure(uint32_t tile_n, uint32_t tile_m, uint32_t threads, struct piano_gemm_config *cfg)
{
   if ((threads != 128 && threads != 256) || tile_n < 16 || tile_m < 16 || tile_n > 128 || tile_m > 128 ||
       (tile_n & (tile_n - 1)) || (tile_m & (tile_m - 1)) ||
       (tile_n * PIANO_GEMM_K_TILE) % threads || (tile_m * PIANO_GEMM_K_TILE) % threads)
      return false;
   for (uint32_t cols = 4; cols; cols >>= 1) {
      const uint32_t tn = tile_n / cols;
      if (tile_n % cols || tile_m * tn % threads)
         continue;
      const uint32_t rows = tile_m * tn / threads;
      if (rows > PIANO_GEMM_MAX_REG || tile_m % rows)
         continue;
      *cfg = (struct piano_gemm_config){
         .tile_n = tile_n, .tile_m = tile_m, .threads = threads, .rows = rows, .cols = cols,
         .shared_bytes = PIANO_GEMM_K_TILE * 4 * ((tile_m + 4) + (tile_n + 4)),
      };
      return cfg->shared_bytes <= PIANO_GEMM_MAX_SHARED;
   }
   return false;
}

static nir_def *
piano_gemm_param(nir_builder *b, unsigned dword)
{
   /* A plain logical SSBO read of the constant parameter buffer. */
   return nir_load_ssbo(b, 1, 32, nir_imm_ivec2(b, 26, 0), nir_imm_int(b, 4 * dword), .align_mul = 4);
}

/* A byte stride from the parameter block as the words the translated shader
 * uses: stride >> 2. */
static nir_def *
piano_gemm_stride(nir_builder *b, unsigned dword)
{
   return nir_ushr_imm(b, piano_gemm_param(b, dword), 2);
}

/* One staging element: in range ? buffer[index] : 0.0f. The select keeps the
 * issued address inside the first word when the element is out of range. */
static void
piano_gemm_stage(nir_builder *b, nir_def *live, nir_def *index, unsigned slot, nir_def *shared)
{
   nir_def *safe = nir_bcsel(b, live, index, nir_imm_int(b, 0));
   nir_def *word = nir_load_ssbo(b, 1, 32, nir_imm_ivec2(b, slot, 0), nir_ishl_imm(b, safe, 2),
                                 .align_mul = 4);
   nir_store_shared(b, nir_bcsel(b, live, word, nir_imm_int(b, 0)), shared,
                    .write_mask = 1, .align_mul = 4);
}

static void
piano_gemm_barrier(nir_builder *b)
{
   nir_barrier(b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP,
               .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
}

/* Builds the whole compute entry. The caller continues with its ordinary
 * storage lowering, so the isam, streaming and partial-storage variants all
 * come from this one program. With ssa false the loop-carried values stay
 * local variables (the host tests interpret that form). */
static nir_shader *
piano_gemm_build_form(const struct nir_shader_compiler_options *options, const struct piano_gemm_config *cfg,
                      bool ssa)
{
   nir_builder stack = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options, "main");
   nir_builder *b = &stack;
   nir_shader *nir = b->shader;
   nir->info.workgroup_size[0] = cfg->threads;
   nir->info.workgroup_size[1] = nir->info.workgroup_size[2] = 1;
   nir->info.shared_size = cfg->shared_bytes;

   const uint32_t tn = cfg->tile_n / cfg->cols; /* threads along n */
   const uint32_t stride_a = (cfg->tile_m + 4) * 4, stride_b = (cfg->tile_n + 4) * 4; /* bytes per k row */
   const uint32_t base_b = PIANO_GEMM_K_TILE * stride_a;

   nir_def *wg = nir_iadd(b, nir_load_workgroup_id(b), nir_load_base_workgroup_id(b, 32));
   nir_def *tid = nir_load_local_invocation_index(b);
   nir_def *count = piano_gemm_param(b, 0), *rows_total = piano_gemm_param(b, 1), *inner = piano_gemm_param(b, 2);
   nir_def *ld_b = piano_gemm_stride(b, 4), *ld_a = piano_gemm_stride(b, 5), *ld_c = piano_gemm_stride(b, 6);
   nir_def *batch_b = piano_gemm_stride(b, 8), *batch_a = piano_gemm_stride(b, 9), *batch_c = piano_gemm_stride(b, 10);
   nir_def *batch = nir_channel(b, wg, 2);
   nir_def *col0 = nir_imul_imm(b, nir_channel(b, wg, 0), cfg->tile_n);
   nir_def *row0 = nir_imul_imm(b, nir_channel(b, wg, 1), cfg->tile_m);
   /* Word offsets of this workgroup's batch slice. */
   nir_def *base_a = nir_imul(b, batch_a, batch);
   nir_def *base_bb = nir_imul(b, batch_b, batch);
   nir_def *base_c = nir_iadd(b, nir_imul(b, batch_c, batch), nir_iadd(b, nir_imul(b, row0, ld_c), col0));
   /* This thread's register tile: rows thread_m.., columns thread_n.. of the C tile. */
   nir_def *thread_m = nir_imul_imm(b, nir_udiv_imm(b, tid, tn), cfg->rows);
   nir_def *thread_n = nir_imul_imm(b, nir_umod_imm(b, tid, tn), cfg->cols);

   nir_variable *step = nir_local_variable_create(b->impl, glsl_uint_type(), "k");
   nir_deref_instr *step_at = nir_build_deref_var(b, step);
   nir_deref_instr *acc_at[PIANO_GEMM_MAX_REG][4];
   nir_store_deref(b, step_at, nir_imm_int(b, 0), WRITEMASK_X);
   for (unsigned i = 0; i < cfg->rows; ++i) {
      for (unsigned j = 0; j < cfg->cols; ++j) {
         nir_variable *acc = nir_local_variable_create(b->impl, glsl_float_type(), "acc");
         acc_at[i][j] = nir_build_deref_var(b, acc);
         nir_store_deref(b, acc_at[i][j], nir_imm_float(b, 0.0f), WRITEMASK_X);
      }
   }

   nir_loop *loop = nir_push_loop(b);
   nir_def *k0 = nir_load_deref(b, step_at);
   nir_push_if(b, nir_uge(b, k0, inner));
   nir_jump(b, nir_jump_break);
   nir_pop_if(b, NULL);

   /* Cooperative staging: every thread loads whole tile rows in turn,
    * consecutive threads reading consecutive k (16 per row). The shared tiles
    * are [k][m] and [k][n], so the multiply reads consecutive rows/columns. */
   for (unsigned i = 0; i < cfg->tile_m * PIANO_GEMM_K_TILE / cfg->threads; ++i) {
      nir_def *at = nir_iadd_imm(b, tid, i * cfg->threads);
      nir_def *r = nir_ushr_imm(b, at, 4), *c = nir_iand_imm(b, at, 15);
      nir_def *row = nir_iadd(b, row0, r), *k = nir_iadd(b, k0, c);
      nir_def *live = nir_iand(b, nir_ult(b, row, rows_total), nir_ult(b, k, inner));
      nir_def *index = nir_iadd(b, base_a, nir_iadd(b, k, nir_imul(b, row, ld_a)));
      piano_gemm_stage(b, live, index, 28,
                       nir_iadd(b, nir_imul_imm(b, c, stride_a), nir_ishl_imm(b, r, 2)));
   }
   for (unsigned i = 0; i < cfg->tile_n * PIANO_GEMM_K_TILE / cfg->threads; ++i) {
      nir_def *at = nir_iadd_imm(b, tid, i * cfg->threads);
      nir_def *n = nir_ushr_imm(b, at, 4), *c = nir_iand_imm(b, at, 15);
      nir_def *col = nir_iadd(b, col0, n), *k = nir_iadd(b, k0, c);
      nir_def *live = nir_iand(b, nir_ult(b, col, count), nir_ult(b, k, inner));
      nir_def *index = nir_iadd(b, base_bb, nir_iadd(b, k, nir_imul(b, col, ld_b)));
      piano_gemm_stage(b, live, index, 29,
                       nir_iadd(b, nir_imm_int(b, base_b),
                                nir_iadd(b, nir_imul_imm(b, c, stride_b), nir_ishl_imm(b, n, 2))));
   }
   piano_gemm_barrier(b);

   for (unsigned c = 0; c < PIANO_GEMM_K_TILE; ++c) {
      nir_def *av[2] = {NULL, NULL};
      for (unsigned i = 0; i < DIV_ROUND_UP(cfg->rows, 4u); ++i) {
         const unsigned lanes = MIN2(4u, cfg->rows - 4 * i);
         av[i] = nir_load_shared(b, lanes, 32,
                                 nir_iadd(b, nir_imm_int(b, c * stride_a),
                                          nir_iadd(b, nir_ishl_imm(b, thread_m, 2), nir_imm_int(b, 16 * i))),
                                 .align_mul = 4 * lanes);
      }
      nir_def *bv = nir_load_shared(b, cfg->cols, 32,
                                    nir_iadd(b, nir_imm_int(b, base_b + c * stride_b),
                                             nir_ishl_imm(b, thread_n, 2)),
                                    .align_mul = 4 * cfg->cols);
      for (unsigned i = 0; i < cfg->rows; ++i) {
         for (unsigned j = 0; j < cfg->cols; ++j) {
            nir_def *acc = nir_load_deref(b, acc_at[i][j]);
            acc = nir_fmad(b, nir_channel(b, av[i / 4], i % 4), nir_channel(b, bv, j), acc);
            nir_store_deref(b, acc_at[i][j], acc, WRITEMASK_X);
         }
      }
   }
   piano_gemm_barrier(b);

   nir_store_deref(b, step_at, nir_iadd_imm(b, k0, PIANO_GEMM_K_TILE), WRITEMASK_X);
   nir_pop_loop(b, loop);

   /* Disjoint register tiles: no epilogue barrier and no fence. */
   for (unsigned i = 0; i < cfg->rows; ++i) {
      nir_def *r = nir_iadd_imm(b, thread_m, i);
      nir_def *row_ok = nir_ult(b, nir_iadd(b, row0, r), rows_total);
      nir_def *row_index = nir_iadd(b, base_c, nir_imul(b, r, ld_c));
      for (unsigned j = 0; j < cfg->cols; ++j) {
         nir_def *c = nir_iadd_imm(b, thread_n, j);
         nir_def *live = nir_iand(b, row_ok, nir_ult(b, nir_iadd(b, col0, c), count));
         nir_push_if(b, live);
         nir_store_ssbo(b, nir_load_deref(b, acc_at[i][j]), nir_imm_ivec2(b, 27, 0),
                        nir_ishl_imm(b, nir_iadd(b, row_index, c), 2), .write_mask = 1, .align_mul = 4);
         nir_pop_if(b, NULL);
      }
   }

   if (ssa) {
      NIR_PASS(_, nir, nir_lower_vars_to_ssa);
      nir_opt_copy_prop(nir);
      nir_opt_dce(nir);
   }
   return nir;
}

static nir_shader *
piano_gemm_build(const struct nir_shader_compiler_options *options, const struct piano_gemm_config *cfg)
{
   return piano_gemm_build_form(options, cfg, true);
}

/* ---------------------------------------------------------------------------
 * Recognition. Only the Metal entry names above reach this verifier, and it
 * must still prove every fact the replacement relies on from the NIR:
 *   - buffers: reads only of slots 26 (constant dwords), 28 and 29; writes
 *     only of slot 27 (logical SSBO or the slot's physical root record);
 *     no atomics, no textures, no other memory;
 *   - FP32 arithmetic made of fmul/fadd/ffma only, with no non-zero float
 *     constant (no alpha, no bias) and no read of C (beta = 0);
 *   - address forms, as polynomials over {params dwords, wg, opaque}:
 *       A word  = batchA0*wg.z + ldA*(tileM*wg.y + m) + k, k bounded by K
 *       B word  = batchB0*wg.z + ldB*(tileN*wg.x + n) + k, n bounded by N
 *       C word  = batchC0*wg.z + ldC*(tileM*wg.y + m) + (tileN*wg.x + n)
 *     where the "k" of an A/B word is the additive index and the term that
 *     multiplies the leading dimension is the other one. The guard that
 *     bounds the additive index by K (params[2]) is what proves the layout:
 *     a transposed A or B puts the k index on the leading dimension instead.
 *   Anything not proved rejects the whole shader, which then takes the
 *   normal translated path.
 *
 * TODO(live check): NN (B stored [K, N], k on the row index) is deliberately
 * not recognised: the observed pipelines are all NT, and the NN indexing and
 * function constants need the pad2 mpsprobe trace first (run the probe with
 * PIANO_METAL_DIRECT_TRACE=1 and a fresh PIANO_DIRECT_SHADER_CACHE, then read
 * the buffer(29) loads of the cached NDArrayMatrixMultiplyNNA14 variants).
 * Until then an NN pipeline fails the "k is the additive index" proof and
 * takes the translated path; the fixture's gemm_nn_layout checks that.
 */
enum gp_kind { GP_OPAQUE, GP_PARAM, GP_LD, GP_WG, GP_SIZE, GP_ROOT };
enum { GP_ATOMS = 96, GP_TERMS = 64 };
struct gp_atom {
   const void *def;
   uint8_t kind, index;
};
struct gp_term {
   int64_t coeff;
   uint8_t atom[3];
};
struct gp_poly {
   uint8_t count;
   bool bad;
   struct gp_term term[GP_TERMS];
};
struct gp_ctx {
   struct gp_atom atom[GP_ATOMS];
   unsigned atoms;
   char why[64]; /* the operation that broke the last affine form */
   struct gp_poly *memo; /* per SSA index; count == UINT8_MAX when unset */
   nir_function_impl *impl;
   const nir_variable *active[8]; /* locals being resolved */
   bool cyclic[8];                /* its own value reached it again: loop carried, so opaque */
   unsigned depth;
   unsigned guard_depth;
};

static bool
gp_same_atom(const struct gp_atom *a, const struct gp_atom *b)
{
   if (a->kind != b->kind)
      return false;
   if (a->kind == GP_ROOT)
      return a->def == b->def;
   if (a->kind == GP_OPAQUE)
      return a->def == b->def && a->index == b->index;
   return a->index == b->index;
}

static uint8_t
gp_intern(struct gp_ctx *ctx, const void *def, unsigned kind, unsigned index)
{
   const struct gp_atom key = { def, kind, index };
   for (unsigned i = 0; i < ctx->atoms; ++i)
      if (gp_same_atom(&key, &ctx->atom[i]))
         return i + 1;
   if (ctx->atoms == GP_ATOMS)
      return 0;
   ctx->atom[ctx->atoms] = key;
   return ++ctx->atoms;
}

static struct gp_poly
gp_const(int64_t value)
{
   struct gp_poly p = {0};
   if (value)
      p.term[p.count++].coeff = value;
   return p;
}

static struct gp_poly
gp_atom_poly(uint8_t atom)
{
   struct gp_poly p = {0};
   p.term[0].coeff = 1;
   p.term[0].atom[0] = atom;
   p.count = 1;
   return p;
}

static struct gp_poly
gp_bad(void)
{
   struct gp_poly p = {0};
   p.bad = true;
   return p;
}

static int
gp_term_cmp(const void *pa, const void *pb)
{
   const struct gp_term *a = pa, *b = pb;
   for (unsigned i = 0; i < 3; ++i)
      if (a->atom[i] != b->atom[i])
         return a->atom[i] < b->atom[i] ? -1 : 1;
   return 0;
}

static void
gp_canonical(struct gp_poly *p)
{
   qsort(p->term, p->count, sizeof(p->term[0]), gp_term_cmp);
   unsigned out = 0;
   for (unsigned i = 0; i < p->count;) {
      unsigned j = i;
      int64_t sum = 0;
      while (j < p->count && !memcmp(p->term[i].atom, p->term[j].atom, 3))
         sum += p->term[j++].coeff;
      if (sum) {
         p->term[out] = p->term[i];
         p->term[out++].coeff = sum;
      }
      i = j;
   }
   p->count = out;
}

static struct gp_poly
gp_add(struct gp_poly a, const struct gp_poly *b, int sign)
{
   if (a.bad || b->bad)
      return gp_bad();
   for (unsigned i = 0; i < b->count; ++i) {
      if (a.count == GP_TERMS)
         return gp_bad();
      a.term[a.count] = b->term[i];
      a.term[a.count++].coeff *= sign;
   }
   gp_canonical(&a);
   return a;
}

static struct gp_poly
gp_scale(struct gp_poly a, int64_t k)
{
   if (a.bad || !k)
      return k ? a : gp_const(0);
   for (unsigned i = 0; i < a.count; ++i)
      a.term[i].coeff *= k;
   return a;
}

static struct gp_poly
gp_mul(const struct gp_poly *a, const struct gp_poly *b)
{
   if (a->bad || b->bad)
      return gp_bad();
   struct gp_poly out = {0};
   for (unsigned i = 0; i < a->count; ++i) {
      for (unsigned j = 0; j < b->count; ++j) {
         uint8_t atoms[6];
         unsigned n = 0;
         for (unsigned k = 0; k < 3 && a->term[i].atom[k]; ++k)
            atoms[n++] = a->term[i].atom[k];
         for (unsigned k = 0; k < 3 && b->term[j].atom[k]; ++k)
            atoms[n++] = b->term[j].atom[k];
         if (n > 3 || out.count == GP_TERMS)
            return gp_bad();
         struct gp_term t = { a->term[i].coeff * b->term[j].coeff, {0, 0, 0} };
         for (unsigned k = 0; k < n; ++k)
            for (unsigned l = k + 1; l < n; ++l)
               if (atoms[l] < atoms[k]) {
                  uint8_t tmp = atoms[k];
                  atoms[k] = atoms[l];
                  atoms[l] = tmp;
               }
         memcpy(t.atom, atoms, n);
         out.term[out.count++] = t;
      }
   }
   gp_canonical(&out);
   return out;
}

static bool
gp_is_const(nir_def *def, int64_t *value)
{
   if (!nir_def_is_const(def))
      return false;
   nir_scalar s = nir_get_scalar(def, 0);
   if (!nir_scalar_is_const(s))
      return false;
   const uint64_t bits = nir_scalar_as_uint(s);
   *value = def->bit_size == 64 ? (int64_t)bits : (int32_t)bits;
   return true;
}

static struct gp_poly gp_poly_of(struct gp_ctx *ctx, nir_def *def);
static bool gp_contains(const struct gp_poly *all, const struct gp_poly *sub);
static struct gp_poly gp_scalar_poly(struct gp_ctx *ctx, nir_scalar s);
static void gp_dump(const char *what, struct gp_ctx *ctx, const struct gp_poly *p);

/* bcsel(c, x, 0): the AIR bounds clamp of x. */
static bool
gp_clamped(nir_def *def, nir_def **inner)
{
   if (nir_def_is_alu(def)) {
      nir_alu_instr *alu = nir_def_as_alu(def);
      int64_t zero;
      if (alu->op == nir_op_bcsel && gp_is_const(alu->src[2].src.ssa, &zero) && !zero) {
         *inner = alu->src[1].src.ssa;
         return true;
      }
   }
   return false;
}

static bool
gp_slot(nir_intrinsic_instr *intr, unsigned *slot)
{
   nir_scalar index = nir_scalar_resolved(intr->src[0].ssa, 0);
   if (!nir_scalar_is_const(index))
      return false;
   *slot = nir_scalar_as_uint(index);
   return *slot < PIANO_DIRECT_BINDINGS;
}

/* The one real assignment to a function-local scalar: any number of zero
 * initializers plus a single other store. The translator keeps each value in
 * a local that its execution-mask regions assign once, so the store need not
 * dominate the read (both sit under the same mask); every read then sees the
 * stored value or the zero initializer. */
static bool
gp_single_store(nir_function_impl *impl, nir_variable *var, unsigned comp, nir_scalar *value)
{
   nir_def *found = NULL;
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic != nir_intrinsic_store_deref)
            continue;
         nir_deref_instr *d = nir_src_as_deref(intr->src[0]), *whole = d;
         while (d && d->deref_type != nir_deref_type_var)
            d = nir_deref_instr_parent(d);
         if (!d || d->var != var)
            continue;
         /* An element or field store makes the local an aggregate. */
         if (whole != d)
            return false;
         nir_def *stored = intr->src[1].ssa;
         bool zeros = nir_def_is_const(stored);
         for (unsigned c = 0; zeros && c < stored->num_components; ++c) {
            nir_scalar sc = nir_get_scalar(stored, c);
            zeros = nir_scalar_is_const(sc) && !nir_scalar_as_uint(sc);
         }
         if (zeros)
            continue;
         if (found)
            return false;
         /* A vector local is assigned whole, channel for channel. */
         if (!(nir_intrinsic_write_mask(intr) & (1u << comp)) || comp >= stored->num_components)
            return false;
         found = stored;
      }
   }
   if (!found)
      return false;
   *value = nir_get_scalar(found, comp);
   return true;
}

static struct gp_poly
gp_poly_of(struct gp_ctx *ctx, nir_def *def)
{
   if (!def)
      return gp_bad();
   if (def->num_components == 1 && ctx->memo[def->index].count != UINT8_MAX)
      return ctx->memo[def->index];
   struct gp_poly p = gp_scalar_poly(ctx, nir_get_scalar(def, 0));
   if (def->num_components == 1 && !p.bad)
      ctx->memo[def->index] = p;
   return p;
}

static nir_alu_instr *
gp_alu(nir_def *def, nir_op op)
{
   if (!nir_def_is_alu(def) || nir_def_as_alu(def)->op != op || def->num_components != 1)
      return NULL;
   return nir_def_as_alu(def);
}

/* pack_64_2x32(load_ubo(air_roots, byte)): one physical root record field. */
static bool
gp_root_field(nir_def *def, unsigned byte)
{
   nir_alu_instr *pack = gp_alu(def, nir_op_pack_64_2x32);
   if (!pack)
      return false;
   nir_def *load = pack->src[0].src.ssa;
   if (!nir_def_is_intrinsic(load))
      return false;
   nir_intrinsic_instr *intr = nir_def_as_intrinsic(load);
   nir_scalar ubo = nir_scalar_resolved(intr->src[0].ssa, 0);
   nir_scalar offset = nir_scalar_resolved(intr->src[1].ssa, 0);
   return intr->intrinsic == nir_intrinsic_load_ubo && nir_scalar_is_const(ubo) &&
          nir_scalar_is_const(offset) && nir_scalar_as_uint(ubo) == PIANO_DIRECT_AIR_ROOT_UBO &&
          nir_scalar_as_uint(offset) == byte;
}

/* The AIR pointer authentication of a physical store into slot 27. The
 * record address takes the byte offset plus the record's kind word, less the
 * offset's own low two bits (zero for a whole word), which then return:
 *   address = bcsel(ok, R928 + ((u2u64(off) + R952) - pack(off_lo & 3, 0)), R32)
 *             [ + u2u64((off_lo & 3) >> 2) << 2 ]
 * Returns the raw byte offset. */
static nir_def *
gp_physical_offset(nir_def *address)
{
   if (nir_def_is_alu(address) && nir_def_as_alu(address)->op == nir_op_bcsel)
      address = nir_def_as_alu(address)->src[1].src.ssa;
   const nir_alu_instr *add = gp_alu(address, nir_op_iadd);
   if (!add)
      return NULL;
   nir_def *low = add->src[1].src.ssa, *base = add->src[0].src.ssa;
   const nir_alu_instr *shift = gp_alu(low, nir_op_ishl);
   if (shift) {
      int64_t two;
      nir_alu_instr *widen = gp_alu(shift->src[0].src.ssa, nir_op_u2u64);
      nir_alu_instr *shr = widen ? gp_alu(widen->src[0].src.ssa, nir_op_ushr) : NULL;
      if (!shr || !gp_is_const(shift->src[1].src.ssa, &two) || two != 2)
         return NULL;
      if (nir_def_is_alu(base) && nir_def_as_alu(base)->op == nir_op_bcsel)
         base = nir_def_as_alu(base)->src[1].src.ssa;
      add = gp_alu(base, nir_op_iadd);
      if (!add)
         return NULL;
      low = add->src[1].src.ssa;
      base = add->src[0].src.ssa;
   }
   if (!gp_root_field(base, (2 + 27) * 32))
      return NULL;
   /* low = (u2u64(off) + R952) - pack(off_lo & 3, 0) */
   nir_alu_instr *sum = gp_alu(low, nir_op_iadd);
   if (!sum)
      return NULL;
   nir_alu_instr *neg = gp_alu(sum->src[1].src.ssa, nir_op_ineg);
   nir_alu_instr *inner = gp_alu(sum->src[0].src.ssa, nir_op_iadd);
   /* inner = u2u64(off) + R952 in either order. */
   const unsigned kind = inner && gp_root_field(inner->src[1].src.ssa, (2 + 27) * 32 + 24);
   nir_alu_instr *widen = inner ? gp_alu(inner->src[1 - kind].src.ssa, nir_op_u2u64) : NULL;
   if (!neg || !inner || !widen || !gp_root_field(inner->src[kind].src.ssa, (2 + 27) * 32 + 24))
      return NULL;
   nir_alu_instr *pack = gp_alu(neg->src[0].src.ssa, nir_op_pack_64_2x32_split);
   nir_alu_instr *mask = pack ? gp_alu(pack->src[0].src.ssa, nir_op_iand) : NULL;
   nir_alu_instr *split = mask ? gp_alu(mask->src[0].src.ssa, nir_op_unpack_64_2x32_split_x) : NULL;
   nir_alu_instr *again = split ? gp_alu(split->src[0].src.ssa, nir_op_iadd) : NULL;
   int64_t three, zero;
   if (!again)
      return NULL;
   /* again = the same sum, rebuilt from its own low word. */
   if (!((again->src[0].src.ssa == &widen->def &&
          gp_root_field(again->src[1].src.ssa, (2 + 27) * 32 + 24)) ||
         (again->src[1].src.ssa == &widen->def &&
          gp_root_field(again->src[0].src.ssa, (2 + 27) * 32 + 24))))
      return NULL;
   if (!gp_is_const(mask->src[1].src.ssa, &three) || three != 3 ||
       !gp_is_const(pack->src[1].src.ssa, &zero) || zero)
      return NULL;
   return widen->src[0].src.ssa;
}

static struct gp_poly
gp_scalar_poly(struct gp_ctx *ctx, nir_scalar s)
{
   int64_t value;
   if (nir_scalar_is_const(s)) {
      value = s.def->bit_size == 64 ? (int64_t)nir_scalar_as_uint(s) : (int32_t)nir_scalar_as_uint(s);
      return gp_const(value);
   }
   if (nir_scalar_is_alu(s)) {
      const nir_alu_instr *alu = nir_instr_as_alu(nir_def_instr(s.def));
      const unsigned comp = s.comp;
      /* The instruction's source array is sized by the opcode's input count:
       * a one- or two-input ALU has no src[2], and a one-input one has no
       * src[1], so only the sources the opcode actually declares are read. */
      const unsigned inputs = nir_op_infos[alu->op].num_inputs;
      nir_scalar sa = { alu->src[0].src.ssa, alu->src[0].swizzle[comp] };
      nir_scalar sb = inputs > 1
         ? (nir_scalar){ alu->src[1].src.ssa, alu->src[1].swizzle[comp] } : (nir_scalar){ NULL, 0 };
      nir_scalar sc = inputs > 2
         ? (nir_scalar){ alu->src[2].src.ssa, alu->src[2].swizzle[comp] } : (nir_scalar){ NULL, 0 };
      switch (alu->op) {
      case nir_op_iadd:
      case nir_op_isub: {
         struct gp_poly pa = gp_scalar_poly(ctx, sa), pb = gp_scalar_poly(ctx, sb);
         return gp_add(pa, &pb, alu->op == nir_op_iadd ? 1 : -1);
      }
      case nir_op_ineg:
         return gp_scale(gp_scalar_poly(ctx, sa), -1);
      case nir_op_imul: {
         struct gp_poly pa = gp_scalar_poly(ctx, sa), pb = gp_scalar_poly(ctx, sb);
         return gp_mul(&pa, &pb);
      }
      case nir_op_ishl:
         if (gp_is_const(alu->src[1].src.ssa, &value) && value >= 0 && value < 31)
            return gp_scale(gp_scalar_poly(ctx, sa), 1 << value);
         break;
      case nir_op_ushr:
         if (gp_is_const(alu->src[1].src.ssa, &value) && !value)
            return gp_scalar_poly(ctx, sa);
         if (gp_is_const(alu->src[1].src.ssa, &value) && value == 2) {
            struct gp_poly inner = gp_scalar_poly(ctx, sa);
            if (inner.bad)
               return inner;
            /* params[dword] >> 2 is a leading dimension in words. */
            if (inner.count == 1 && !inner.term[0].atom[1] && inner.term[0].coeff == 1 &&
                ctx->atom[inner.term[0].atom[0] - 1].kind == GP_PARAM)
               return gp_atom_poly(gp_intern(ctx, NULL, GP_LD, ctx->atom[inner.term[0].atom[0] - 1].index));
            /* Otherwise exact only when every term is a whole word. */
            bool words = true;
            for (unsigned i = 0; i < inner.count; ++i)
               words &= inner.term[i].coeff % 4 == 0;
            if (words) {
               for (unsigned i = 0; i < inner.count; ++i)
                  inner.term[i].coeff /= 4;
               return inner;
            }
         }
         break;
      case nir_op_mov:
         return gp_scalar_poly(ctx, sa);
      case nir_op_vec2:
      case nir_op_vec3:
      case nir_op_vec4: {
         /* Channel c of vecN is its c-th source. */
         nir_scalar channel = { alu->src[comp].src.ssa, alu->src[comp].swizzle[0] };
         return gp_scalar_poly(ctx, channel);
      }
      case nir_op_bcsel:
         /* bcsel(c, x, 0) is the AIR bounds clamp of x; otherwise both arms
          * must agree or the value is not an affine form. */
         if (gp_is_const(alu->src[2].src.ssa, &value) && !value)
            return gp_scalar_poly(ctx, sb);
         struct gp_poly yes = gp_scalar_poly(ctx, sb), no = gp_scalar_poly(ctx, sc);
         if (yes.bad || no.bad || !gp_contains(&yes, &no) || !gp_contains(&no, &yes)) {
            snprintf(ctx->why, sizeof(ctx->why), "select of two forms");
            return gp_bad();
         }
         return yes;
      case nir_op_u2u32:
      case nir_op_u2u64:
      case nir_op_i2i32:
      case nir_op_i2i64:
         /* Width changes keep the low 32 bits of every +, * and <<. */
         if (alu->src[0].src.ssa->bit_size >= 32 && alu->def.bit_size >= 32)
            return gp_scalar_poly(ctx, sa);
         break;
      default:
         break;
      }
      /* Any other operation makes the value an opaque symbol. */
      return gp_atom_poly(gp_intern(ctx, s.def, GP_OPAQUE, s.comp));
   }
   if (nir_scalar_is_intrinsic(s)) {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(nir_def_instr(s.def));
      unsigned slot;
      switch (intr->intrinsic) {
      case nir_intrinsic_load_ssbo:
         if (gp_slot(intr, &slot) && slot == 26 && intr->def.num_components == 1) {
            nir_def *inner;
            nir_def *offset = intr->src[1].ssa;
            const unsigned unit = 1 << MIN2(nir_intrinsic_offset_shift(intr), 2u);
            if (gp_clamped(offset, &inner))
               offset = inner;
            if (gp_is_const(offset, &value) && value * unit % 4 == 0)
               return gp_atom_poly(gp_intern(ctx, NULL, GP_PARAM, value * unit / 4));
         }
         break;
      case nir_intrinsic_get_ssbo_size:
         if (gp_slot(intr, &slot))
            return gp_atom_poly(gp_intern(ctx, NULL, GP_SIZE, slot));
         break;
      case nir_intrinsic_load_workgroup_id:
         return gp_atom_poly(gp_intern(ctx, NULL, GP_WG, s.comp));
      case nir_intrinsic_load_base_workgroup_id:
         return gp_const(0);
      case nir_intrinsic_load_ubo: {
         nir_scalar ubo = nir_scalar_resolved(intr->src[0].ssa, 0);
         nir_scalar byte = nir_scalar_resolved(intr->src[1].ssa, 0);
         if (nir_scalar_is_const(ubo) && nir_scalar_is_const(byte) &&
             nir_scalar_as_uint(ubo) == PIANO_DIRECT_AIR_ROOT_UBO)
            return gp_atom_poly(gp_intern(ctx, (void *)(uintptr_t)nir_scalar_as_uint(byte), GP_ROOT, 0));
         break;
      }
      case nir_intrinsic_load_deref: {
         nir_deref_instr *d = nir_src_as_deref(intr->src[0]);
         nir_scalar stored = {0};
         if (d && d->deref_type == nir_deref_type_var && d->var->data.mode == nir_var_function_temp &&
             ctx->depth < ARRAY_SIZE(ctx->active)) {
            for (unsigned i = 0; i < ctx->depth; ++i)
               if (ctx->active[i] == d->var) {
                  ctx->cyclic[i] = true;
                  return gp_atom_poly(gp_intern(ctx, s.def, GP_OPAQUE, s.comp));
               }
            if (gp_single_store(ctx->impl, d->var, s.comp, &stored)) {
               const unsigned at = ctx->depth++;
               ctx->active[at] = d->var;
               ctx->cyclic[at] = false;
               struct gp_poly resolved = gp_scalar_poly(ctx, stored);
               ctx->depth--;
               if (!ctx->cyclic[at])
                  return resolved;
            }
         }
         break;
      }
      default:
         break;
      }
   }
   /* Anything else is an opaque symbol; its identity is the SSA component. */
   return gp_atom_poly(gp_intern(ctx, s.def, GP_OPAQUE, s.comp));
}

/* --------------------------------------------------------------- rules --- */
struct gp_bound {
   struct gp_poly index, limit; /* index < limit */
};
enum { GP_BOUNDS = 24, GP_REASON = 96 };
struct gp_access {
   struct gp_poly poly; /* word offset */
   struct gp_bound bound[GP_BOUNDS];
   unsigned bounds;
};

static void
gp_dump(const char *what, struct gp_ctx *ctx, const struct gp_poly *p)
{
   if (!getenv("PIANO_DIRECT_GEMM_DEBUG"))
      return;
   fprintf(stderr, "gemm-poly %s:%s", what, p->bad ? " BAD" : "");
   for (unsigned i = 0; i < p->count; ++i) {
      fprintf(stderr, " %lld", (long long)p->term[i].coeff);
      for (unsigned k = 0; k < 3 && p->term[i].atom[k]; ++k) {
         const struct gp_atom *a = &ctx->atom[p->term[i].atom[k] - 1];
         static const char kind[] = { '?', 'P', 'L', 'W', 'S', 'R' };
         if (a->kind == GP_OPAQUE) {
            const nir_def *d = a->def;
            const nir_instr *in = nir_def_instr(d);
            fprintf(stderr, "*x%u.%u(", d->index, a->index);
            if (in->type == nir_instr_type_intrinsic) {
               const nir_intrinsic_instr *ii = nir_instr_as_intrinsic(in);
               fprintf(stderr, "%s", nir_intrinsic_infos[ii->intrinsic].name);
               if (ii->intrinsic == nir_intrinsic_load_deref) {
                  const nir_deref_instr *dd = nir_src_as_deref(ii->src[0]);
                  while (dd && dd->deref_type != nir_deref_type_var)
                     dd = nir_deref_instr_parent(dd);
                  if (dd)
                     fprintf(stderr, ":%s", dd->var->name ? dd->var->name : "?");
               }
            } else if (in->type == nir_instr_type_alu) {
               fprintf(stderr, "%s", nir_op_infos[nir_instr_as_alu(in)->op].name);
            } else {
               fprintf(stderr, "t%u", in->type);
            }
            fprintf(stderr, ")");
         }
         else
            fprintf(stderr, "*%c%u", kind[a->kind], a->index);
      }
   }
   fprintf(stderr, "\n");
}

/* The EdgeCase copy extent is umin(base + tile, N) - base: the guard
 * index < extent holds exactly when base + index < N for an index inside the
 * tile. Reading each umin(a, b) term as the operand b that carries a
 * parameter keeps that dimension bound (umin(a, b) <= b), which is the fact
 * the operand checks need. */
static void
gp_weaken_min(struct gp_ctx *ctx, struct gp_poly *limit)
{
   for (unsigned i = 0; i < limit->count; ++i) {
      if (limit->term[i].coeff != 1 || limit->term[i].atom[1])
         continue;
      const struct gp_atom *atom = &ctx->atom[limit->term[i].atom[0] - 1];
      if (atom->kind != GP_OPAQUE || !nir_def_is_alu((nir_def *)atom->def))
         continue;
      nir_alu_instr *alu = nir_def_as_alu((nir_def *)atom->def);
      if (alu->op != nir_op_umin || alu->def.num_components != 1)
         continue;
      for (unsigned side = 0; side < 2; ++side) {
         struct gp_poly bound = gp_poly_of(ctx, alu->src[side].src.ssa);
         bool has_param = !bound.bad;
         for (unsigned t = 0; has_param && t < bound.count; ++t)
            has_param = bound.term[t].atom[0] && !bound.term[t].atom[1] &&
                        ctx->atom[bound.term[t].atom[0] - 1].kind == GP_PARAM;
         if (!has_param || bound.count != 1)
            continue;
         struct gp_poly rest = *limit;
         memmove(&rest.term[i], &rest.term[i + 1], (rest.count - i - 1) * sizeof(rest.term[0]));
         rest.count--;
         *limit = gp_add(rest, &bound, 1);
         return;
      }
   }
}

/* Collects index < limit facts from a guard condition. */
static void
gp_bounds_of(struct gp_ctx *ctx, nir_def *cond, struct gp_access *acc)
{
   /* A guard kept in a local bool that one store assigns (the translator's
    * execution-mask form) reads as the condition it was assigned. */
   if (nir_def_is_intrinsic(cond) && nir_def_as_intrinsic(cond)->intrinsic == nir_intrinsic_load_deref &&
       cond->num_components == 1 && ctx->guard_depth < 8) {
      nir_deref_instr *d = nir_src_as_deref(nir_def_as_intrinsic(cond)->src[0]);
      nir_scalar stored;
      if (d && d->deref_type == nir_deref_type_var && d->var->data.mode == nir_var_function_temp &&
          gp_single_store(ctx->impl, d->var, 0, &stored) && stored.def != cond) {
         ctx->guard_depth++;
         gp_bounds_of(ctx, stored.def, acc);
         ctx->guard_depth--;
      }
      return;
   }
   if (!nir_def_is_alu(cond))
      return;
   nir_alu_instr *alu = nir_def_as_alu(cond);
   if (alu->op == nir_op_iand && alu->def.num_components == 1) {
      gp_bounds_of(ctx, alu->src[0].src.ssa, acc);
      gp_bounds_of(ctx, alu->src[1].src.ssa, acc);
      return;
   }
   unsigned x, y;
   if (alu->op == nir_op_ult) {
      x = 0;
      y = 1;
   } else if (alu->op == nir_op_uge) {
      x = 1;
      y = 0;
   } else {
      return;
   }
   struct gp_poly index = gp_poly_of(ctx, alu->src[x].src.ssa);
   struct gp_poly limit = gp_poly_of(ctx, alu->src[y].src.ssa);
   if (index.bad || limit.bad || acc->bounds == GP_BOUNDS)
      return;
   gp_weaken_min(ctx, &limit);
   if (limit.bad)
      return;
   /* A buffer length check bounds nothing that matters here. */
   for (unsigned i = 0; i < limit.count; ++i)
      for (unsigned k = 0; k < 3; ++k)
         if (limit.term[i].atom[k] && ctx->atom[limit.term[i].atom[k] - 1].kind == GP_SIZE)
            return;
   acc->bound[acc->bounds].index = index;
   acc->bound[acc->bounds].limit = limit;
   acc->bounds++;
}

/* Every condition of an enclosing then-branch guards the instruction. */
static void
gp_enclosing(struct gp_ctx *ctx, nir_instr *instr, struct gp_access *acc)
{
   for (nir_cf_node *node = &instr->block->cf_node; node->parent; node = node->parent) {
      if (node->parent->type != nir_cf_node_if)
         continue;
      nir_if *branch = nir_cf_node_as_if(node->parent);
      bool then_side = false;
      for (struct exec_node *e = exec_list_get_head(&branch->then_list);
           !exec_node_is_tail_sentinel(e) && !then_side; e = exec_node_get_next(e))
         then_side = exec_node_data(nir_cf_node, e, node) == node;
      if (then_side)
         gp_bounds_of(ctx, branch->condition.ssa, acc);
   }
}

/* Terms are canonical: atoms ascending, zero padding last. */
static bool
gp_term_present(const struct gp_poly *p, int64_t coeff, uint8_t a, uint8_t b, uint8_t c)
{
   uint8_t atoms[3] = { a, b, c };
   for (unsigned i = 0; i < 3; ++i)
      for (unsigned j = i + 1; j < 3; ++j)
         if (atoms[j] && (!atoms[i] || atoms[j] < atoms[i])) {
            uint8_t tmp = atoms[i];
            atoms[i] = atoms[j];
            atoms[j] = tmp;
         }
   for (unsigned i = 0; i < p->count; ++i)
      if (p->term[i].coeff == coeff && !memcmp(p->term[i].atom, atoms, 3))
         return true;
   return false;
}

static int
gp_find(const struct gp_poly *p, int64_t coeff, uint8_t a, uint8_t b, uint8_t c)
{
   uint8_t atoms[3] = { a, b, c };
   for (unsigned i = 0; i < 3; ++i)
      for (unsigned j = i + 1; j < 3; ++j)
         if (atoms[j] && (!atoms[i] || atoms[j] < atoms[i])) {
            uint8_t tmp = atoms[i];
            atoms[i] = atoms[j];
            atoms[j] = tmp;
         }
   for (unsigned i = 0; i < p->count; ++i)
      if (p->term[i].coeff == coeff && !memcmp(p->term[i].atom, atoms, 3))
         return i;
   return -1;
}

static bool
gp_contains(const struct gp_poly *all, const struct gp_poly *sub)
{
   for (unsigned i = 0; i < sub->count; ++i)
      if (!gp_term_present(all, sub->term[i].coeff, sub->term[i].atom[0], sub->term[i].atom[1],
                           sub->term[i].atom[2]))
         return false;
   return true;
}

/* Every atom of sub co-occurs with `with` in some term of all. */
static bool
gp_atoms_among(const struct gp_poly *all, uint8_t with, const struct gp_poly *sub)
{
   for (unsigned i = 0; i < sub->count; ++i) {
      for (unsigned k = 0; k < 3 && sub->term[i].atom[k]; ++k) {
         bool found = false;
         for (unsigned j = 0; j < all->count && !found; ++j)
            found = gp_term_present(all, all->term[j].coeff, with, sub->term[i].atom[k], 0);
         if (!found)
            return false;
      }
   }
   return true;
}

static void
gp_split(const struct gp_poly *p, uint8_t atom, struct gp_poly *with, struct gp_poly *without)
{
   *with = *without = (struct gp_poly){0};
   for (unsigned i = 0; i < p->count; ++i) {
      struct gp_poly *into = without;
      for (unsigned k = 0; k < 3; ++k)
         if (p->term[i].atom[k] == atom)
            into = with;
      into->term[into->count++] = p->term[i];
   }
}

/* Some guard reads index < limit with index equal to `part` and the limit
 * carrying params[dword] with unit weight. */
static bool
gp_bounded(struct gp_ctx *ctx, const struct gp_access *acc, const struct gp_poly *part, unsigned dword)
{
   const uint8_t param = gp_intern(ctx, NULL, GP_PARAM, dword);
   if (!param)
      return false;
   for (unsigned i = 0; i < acc->bounds; ++i)
      if (gp_term_present(&acc->bound[i].limit, 1, param, 0, 0) && acc->bound[i].index.count == part->count &&
          gp_contains(&acc->bound[i].index, part))
         return true;
   return false;
}

/* Some guard bounds one opaque index by params[dword], that index being an
 * atom of the terms multiplied by `with`. */
static bool
gp_index_bounded(struct gp_ctx *ctx, const struct gp_access *acc, const struct gp_poly *amongs, uint8_t with,
                 unsigned dword)
{
   const uint8_t param = gp_intern(ctx, NULL, GP_PARAM, dword);
   if (!param)
      return false;
   for (unsigned i = 0; i < acc->bounds; ++i)
      if (gp_term_present(&acc->bound[i].limit, 1, param, 0, 0) && acc->bound[i].index.count == 1 &&
          acc->bound[i].index.term[0].atom[1] == 0 &&
          ctx->atom[acc->bound[i].index.term[0].atom[0] - 1].kind == GP_OPAQUE &&
          gp_atoms_among(amongs, with, &acc->bound[i].index))
         return true;
   return false;
}

/* Only the dims, strides and batch-0 strides may shape an address. */
static bool
gp_atoms_known(struct gp_ctx *ctx, const struct gp_poly *p)
{
   for (unsigned i = 0; i < p->count; ++i)
      for (unsigned k = 0; k < 3; ++k) {
         const uint8_t id = p->term[i].atom[k];
         if (!id)
            continue;
         const struct gp_atom *a = &ctx->atom[id - 1];
         if (a->kind == GP_LD && a->index != 4 && a->index != 5 && a->index != 6 &&
             (a->index < 8 || a->index > 10))
            return false;
         if (a->kind == GP_PARAM && a->index > 2)
            return false;
      }
   return true;
}


/* Some guard bounds the whole row/column index (everything the leading
 * dimension multiplies, e.g. tile * wg + local) by params[dword]. */
static bool
gp_whole_index_bounded(struct gp_ctx *ctx, const struct gp_access *acc, const struct gp_poly *with, uint8_t ld,
                       unsigned dword)
{
   const uint8_t param = gp_intern(ctx, NULL, GP_PARAM, dword);
   if (!param || !with->count)
      return false;
   struct gp_poly index = {0};
   for (unsigned i = 0; i < with->count; ++i) {
      struct gp_term t = with->term[i];
      unsigned at = 3;
      for (unsigned k = 0; k < 3; ++k)
         if (t.atom[k] == ld && at == 3)
            at = k;
      if (at == 3)
         return false;
      for (unsigned k = at; k < 2; ++k)
         t.atom[k] = t.atom[k + 1];
      t.atom[2] = 0;
      index.term[index.count++] = t;
   }
   gp_canonical(&index);
   for (unsigned i = 0; i < acc->bounds; ++i)
      if (gp_term_present(&acc->bound[i].limit, 1, param, 0, 0) && acc->bound[i].index.count == index.count &&
          gp_contains(&acc->bound[i].index, &index))
         return true;
   return false;
}

/* A or B: words = batch*wg.z + ld*(tile*wg.axis + index) + k with the additive
 * index bounded by K and the other index bounded by the matrix extent. */
static bool
gp_operand(struct gp_ctx *ctx, struct gp_access *acc, unsigned ld_dword, unsigned batch_dword,
           unsigned extent_dword, unsigned axis, uint32_t *tile, unsigned other_axis, char *reason)
{
   const uint8_t ld = gp_intern(ctx, NULL, GP_LD, ld_dword);
   const uint8_t batch = gp_intern(ctx, NULL, GP_LD, batch_dword);
   const uint8_t wg_z = gp_intern(ctx, NULL, GP_WG, 2);
   const uint8_t wg_axis = gp_intern(ctx, NULL, GP_WG, axis);
   const uint8_t wg_other = gp_intern(ctx, NULL, GP_WG, other_axis);
   const char which = ld_dword == 5 ? 'A' : 'B';
   gp_dump(which == 'A' ? "A" : "B", ctx, &acc->poly);
   if (!ld || !batch)
      return false;
   if (acc->poly.bad) {
      snprintf(reason, GP_REASON, "operand %c: address is not an affine form (%s)", which, ctx->why);
      return false;
   }
   struct gp_poly with, without;
   gp_split(&acc->poly, ld, &with, &without);
   /* tile * ld * wg.axis, with tile a power of two the whole tile spans. */
   *tile = 0;
   for (unsigned i = 0; i < with.count; ++i) {
      if (with.term[i].atom[0] != ld && with.term[i].atom[1] != ld)
         continue;
      if (gp_term_present(&with, with.term[i].coeff, ld, wg_axis, 0)) {
         if (*tile || (with.term[i].coeff & (with.term[i].coeff - 1)) || with.term[i].coeff > 128) {
            snprintf(reason, GP_REASON, "operand %c: tile %lld is not a power of two", which,
                     (long long)with.term[i].coeff);
            return false;
         }
         *tile = with.term[i].coeff;
      }
   }
   if (!*tile || !gp_atoms_known(ctx, &acc->poly)) {
      snprintf(reason, GP_REASON, "operand %c: no ld * wg.%c term", which, axis == 1 ? 'y' : 'x');
      return false;
   }
   for (unsigned i = 0; i < acc->poly.count; ++i) {
      for (unsigned k = 0; k < 3; ++k) {
         if (acc->poly.term[i].atom[k] != wg_other)
            continue;
         snprintf(reason, GP_REASON, "operand %c: the other grid axis is in the address", which);
         return false;
      }
   }
   if (!gp_term_present(&without, 1, batch, wg_z, 0)) {
      snprintf(reason, GP_REASON, "operand %c: no batch stride term", which);
      return false;
   }
   /* k = everything but the batch term. */
   struct gp_poly k = without;
   const int at = gp_find(&k, 1, batch, wg_z, 0);
   if (at < 0) {
      snprintf(reason, GP_REASON, "operand %c: no batch stride term", which);
      return false;
   }
   memmove(&k.term[at], &k.term[at + 1], (k.count - at - 1) * sizeof(k.term[0]));
   k.count--;
   if (!k.count) {
      snprintf(reason, GP_REASON, "operand %c: no additive index", which);
      return false;
   }
   if (!gp_bounded(ctx, acc, &k, 2)) {
      snprintf(reason, GP_REASON, "operand %c: additive index not bounded by K (%u bounds)", which, acc->bounds);
      return false;
   }
   if (!gp_index_bounded(ctx, acc, &with, ld, extent_dword) &&
       !gp_whole_index_bounded(ctx, acc, &with, ld, extent_dword)) {
      snprintf(reason, GP_REASON, "operand %c: the %c index is not bounded by the extent", which,
               ld_dword == 5 ? 'M' : 'N');
      return false;
   }
   return true;
}

/* C words = batch*wg.z + ldC*(tileM*wg.y + m) + (tileN*wg.x + n). */
static bool
gp_output(struct gp_ctx *ctx, struct gp_access *acc, uint32_t tile_n, uint32_t tile_m, char *reason)
{
   const uint8_t ld = gp_intern(ctx, NULL, GP_LD, 6);
   const uint8_t batch = gp_intern(ctx, NULL, GP_LD, 10);
   const uint8_t wg_x = gp_intern(ctx, NULL, GP_WG, 0);
   const uint8_t wg_y = gp_intern(ctx, NULL, GP_WG, 1);
   const uint8_t wg_z = gp_intern(ctx, NULL, GP_WG, 2);
   gp_dump("C", ctx, &acc->poly);
   if (!ld || !batch || acc->poly.bad || !gp_atoms_known(ctx, &acc->poly)) {
      snprintf(reason, GP_REASON, "C: address is not an affine form");
      return false;
   }
   struct gp_poly with, without;
   gp_split(&acc->poly, ld, &with, &without);
   if (!gp_term_present(&with, tile_m, ld, wg_y, 0) || !gp_term_present(&without, tile_n, wg_x, 0, 0) ||
       !gp_term_present(&without, 1, batch, wg_z, 0)) {
      snprintf(reason, GP_REASON, "C: tile %ux%u or batch term missing", tile_n, tile_m);
      return false;
   }
   for (unsigned i = 0; i < acc->poly.count; ++i) {
      /* Rows never run along wg.x, columns never multiply ldC. */
      if (gp_term_present(&acc->poly, acc->poly.term[i].coeff, ld, wg_x, 0) ||
          gp_term_present(&acc->poly, acc->poly.term[i].coeff, wg_y, 0, 0)) {
         snprintf(reason, GP_REASON, "C: a row or column term runs along the wrong axis");
         return false;
      }
   }
   return true;
}

static bool
gp_allowed_dword(unsigned dword)
{
static const unsigned allowed[] = { 0, 1, 2, 4, 5, 6, 8, 9, 10 };
for (unsigned i = 0; i < ARRAY_SIZE(allowed); ++i)
   if (allowed[i] == dword)
      return true;
return false;
}

/* Proves the shader at the point where AIR buffers are logical load_ssbo
 * and store_ssbo accesses (slot 27 may still be a physical root record).
 * On success *cfg describes the replacement. */
static bool
piano_gemm_recognize(nir_shader *nir, struct piano_gemm_config *cfg, char *reason)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_index_ssa_defs(impl);
   struct gp_ctx ctx = { .impl = impl };
   ctx.memo = calloc(impl->ssa_alloc + 1, sizeof(struct gp_poly));
   if (!ctx.memo) {
      snprintf(reason, GP_REASON, "out of memory");
      return false;
   }
   for (unsigned i = 0; i <= impl->ssa_alloc; ++i)
      ctx.memo[i].count = UINT8_MAX;

   unsigned a_loads = 0, b_loads = 0, c_stores = 0, products = 0, sums = 0;
   uint32_t tile_n = 0, tile_m = 0, tile_n_c = 0, tile_m_c = 0;
   bool ok = true;
   nir_def *wg_raw = NULL, *wg_base = NULL;
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (!ok)
            break;
         if (instr->type == nir_instr_type_alu) {
            const nir_alu_instr *alu = nir_instr_as_alu(instr);
            const nir_op_info info = nir_op_infos[alu->op];
            const bool fl = info.num_inputs && (info.output_type == nir_type_float ||
                                                info.input_types[0] == nir_type_float ||
                                                (info.num_inputs > 1 && info.input_types[1] == nir_type_float));
            /* No half precision anywhere. */
            ok = alu->def.bit_size != 16;
            for (unsigned i = 0; ok && i < info.num_inputs; ++i)
               ok = alu->src[i].src.ssa->bit_size != 16;
            if (ok && fl) {
               /* The product is fmul/fadd or ffma; nothing else touches a
                * float, and no non-zero constant enters (alpha, beta, bias). */
               ok = alu->op == nir_op_ffma || alu->op == nir_op_fmul || alu->op == nir_op_fadd ||
                    alu->op == nir_op_fneg || alu->op == nir_op_mov;
               for (unsigned i = 0; ok && i < info.num_inputs; ++i) {
                  int64_t bits;
                  if (gp_is_const(alu->src[i].src.ssa, &bits) && bits)
                     ok = false;
               }
               products += alu->op == nir_op_fmul || alu->op == nir_op_ffma;
               sums += alu->op == nir_op_fadd;
            }
            continue;
         }
         if (instr->type != nir_instr_type_intrinsic) {
            ok = instr->type == nir_instr_type_deref || instr->type == nir_instr_type_jump ||
                 instr->type == nir_instr_type_phi || instr->type == nir_instr_type_undef ||
                 instr->type == nir_instr_type_load_const;
            if (!ok)
               snprintf(reason, GP_REASON, "instruction type %d", instr->type);
            continue;
         }
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         const nir_intrinsic_op op = intr->intrinsic;
         if (op == nir_intrinsic_load_ssbo || op == nir_intrinsic_store_ssbo ||
             op == nir_intrinsic_get_ssbo_size) {
            unsigned slot;
            const nir_def *value = op == nir_intrinsic_store_ssbo ? intr->src[0].ssa : &intr->def;
            if (!gp_slot(intr, &slot) || (op != nir_intrinsic_get_ssbo_size &&
                                          (value->bit_size != 32 || value->num_components != 1))) {
               ok = false;
               break;
            }
            if (op == nir_intrinsic_get_ssbo_size) {
               ok = slot == 26 || slot == 28 || slot == 29;
               continue;
            }
            if (slot == 26) {
               /* Only the known constant words, read as whole scalars. */
               nir_def *offset = intr->src[1].ssa, *inner;
               int64_t dword;
               const unsigned unit = 1 << nir_intrinsic_offset_shift(intr);
               ok = op == nir_intrinsic_load_ssbo && intr->def.num_components == 1 &&
                    gp_clamped(offset, &inner) && gp_is_const(inner, &dword) &&
                    dword * unit % 4 == 0 && gp_allowed_dword(dword * unit / 4);
               if (!ok)
                  snprintf(reason, GP_REASON, "params read is not a known constant word (%lld x %u)", dword, unit);
               continue;
            }
            struct gp_access acc = {0};
            gp_enclosing(&ctx, instr, &acc);
            /* The offset unit is a byte, half or word; make it words. */
            const unsigned unit = 1 << MIN2(nir_intrinsic_offset_shift(intr), 2u);
            nir_def *offset = intr->src[op == nir_intrinsic_store_ssbo ? 2 : 1].ssa, *inner;
            /* The AIR bounds clamp of the address keeps the true word. */
            if (gp_clamped(offset, &inner)) {
               gp_bounds_of(&ctx, nir_def_as_alu(offset)->src[0].src.ssa, &acc);
               offset = inner;
            }
            struct gp_poly words = gp_poly_of(&ctx, offset);
            ok = nir_intrinsic_offset_shift(intr) <= 2 && !words.bad;
            for (unsigned i = 0; ok && i < words.count; ++i) {
               if (unit < 4 && words.term[i].coeff % (4 / unit))
                  ok = false;
               words.term[i].coeff = words.term[i].coeff * unit / 4;
            }
            acc.poly = words;
            if (slot == 28 && op == nir_intrinsic_load_ssbo) {
               a_loads++;
               ok = gp_operand(&ctx, &acc, 5, 9, 1, 1, &tile_m, 0, reason) && (!tile_m_c || tile_m_c == tile_m);
            } else if (slot == 29 && op == nir_intrinsic_load_ssbo) {
               b_loads++;
               ok = gp_operand(&ctx, &acc, 4, 8, 0, 0, &tile_n, 1, reason);
            } else if (slot == 27 && op == nir_intrinsic_store_ssbo) {
               c_stores++;
               tile_m_c = tile_m;
               tile_n_c = tile_n;
               ok = gp_output(&ctx, &acc, tile_n, tile_m, reason);
            } else {
               ok = false;
            }
            if (!ok && !*reason)
               snprintf(reason, GP_REASON, "slot %u access is not the matrix multiply form", slot);
            continue;
         }
         if (op == nir_intrinsic_store_global || op == nir_intrinsic_store_global_offset) {
            nir_def *offset = gp_physical_offset(intr->src[1].ssa);
            if (!offset) {
               snprintf(reason, GP_REASON, "C: physical store is not the slot 27 record form");
               ok = false;
               break;
            }
            struct gp_access acc = {0};
            gp_enclosing(&ctx, instr, &acc);
            acc.poly = gp_poly_of(&ctx, offset);
            /* The record offset is in bytes. */
            ok = !acc.poly.bad;
            for (unsigned i = 0; ok && i < acc.poly.count; ++i) {
               if (acc.poly.term[i].coeff % 4)
                  ok = false;
               else
                  acc.poly.term[i].coeff /= 4;
            }
            c_stores++;
            tile_m_c = tile_m;
            tile_n_c = tile_n;
            ok = !acc.poly.bad && gp_output(&ctx, &acc, tile_n, tile_m, reason);
            continue;
         }
         /* The EdgeCase entry keeps a workgroup flag in threadgroup memory. */
         if (op == nir_intrinsic_deref_atomic || op == nir_intrinsic_deref_atomic_swap) {
            nir_deref_instr *d = nir_src_as_deref(intr->src[0]);
            while (d && d->deref_type != nir_deref_type_var)
               d = nir_deref_instr_parent(d);
            ok = d && d->deref_type == nir_deref_type_var && d->var->data.mode == nir_var_mem_shared;
            if (!ok)
               snprintf(reason, GP_REASON, "an atomic outside threadgroup memory");
            continue;
         }
         if (op == nir_intrinsic_load_global || op == nir_intrinsic_load_global_offset ||
             op == nir_intrinsic_load_global_constant || op == nir_intrinsic_ssbo_atomic ||
             op == nir_intrinsic_ssbo_atomic_swap || op == nir_intrinsic_global_atomic ||
             op == nir_intrinsic_global_atomic_swap || op == nir_intrinsic_image_deref_load ||
             op == nir_intrinsic_image_deref_store || op == nir_intrinsic_load_uniform ||
             op == nir_intrinsic_load_push_constant || op == nir_intrinsic_load_input ||
             op == nir_intrinsic_load_output) {
            ok = false;
            snprintf(reason, GP_REASON, "forbidden intrinsic %s", nir_intrinsic_infos[op].name);
            break;
         }
         if (op == nir_intrinsic_load_ubo) {
            /* Only slot 27's root record and the null record. */
            nir_scalar ubo = nir_scalar_resolved(intr->src[0].ssa, 0);
            nir_scalar byte = nir_scalar_resolved(intr->src[1].ssa, 0);
            const uint32_t at = nir_scalar_is_const(byte) ? nir_scalar_as_uint(byte) : UINT32_MAX;
            ok = nir_scalar_is_const(ubo) && nir_scalar_as_uint(ubo) == PIANO_DIRECT_AIR_ROOT_UBO &&
                 (at == 32 || at == 928 || at == 944 || at == 952);
            if (!ok)
               snprintf(reason, GP_REASON, "unexpected root record read");
            continue;
         }
         if (op == nir_intrinsic_load_workgroup_id)
            wg_raw = &intr->def;
         if (op == nir_intrinsic_load_base_workgroup_id)
            wg_base = &intr->def;
         switch (op) {
         case nir_intrinsic_load_workgroup_id:
         case nir_intrinsic_load_base_workgroup_id:
         case nir_intrinsic_load_local_invocation_id:
         case nir_intrinsic_load_local_invocation_index:
         case nir_intrinsic_load_subgroup_id:
         case nir_intrinsic_load_subgroup_invocation:
         case nir_intrinsic_load_subgroup_size:
         case nir_intrinsic_load_num_subgroups:
         case nir_intrinsic_load_num_workgroups:
         case nir_intrinsic_load_deref:
         case nir_intrinsic_store_deref:
         case nir_intrinsic_copy_deref:
         case nir_intrinsic_barrier:
         case nir_intrinsic_shuffle_xor:
         case nir_intrinsic_shuffle:
         case nir_intrinsic_shuffle_up:
         case nir_intrinsic_shuffle_down:
         case nir_intrinsic_ballot:
         case nir_intrinsic_ballot_bitfield_extract:
         case nir_intrinsic_ballot_bit_count_reduce:
         case nir_intrinsic_ballot_bit_count_inclusive:
         case nir_intrinsic_ballot_bit_count_exclusive:
         case nir_intrinsic_ballot_find_lsb:
         case nir_intrinsic_ballot_find_msb:
         case nir_intrinsic_load_subgroup_lt_mask:
         case nir_intrinsic_load_subgroup_le_mask:
         case nir_intrinsic_first_invocation:
         case nir_intrinsic_read_first_invocation:
         case nir_intrinsic_read_invocation:
         case nir_intrinsic_vote_any:
         case nir_intrinsic_vote_all:
         case nir_intrinsic_reduce:
         case nir_intrinsic_inclusive_scan:
         case nir_intrinsic_exclusive_scan:
         case nir_intrinsic_shared_atomic:
         case nir_intrinsic_shared_atomic_swap:
         case nir_intrinsic_elect:
         case nir_intrinsic_load_kernel_input:
         case nir_intrinsic_is_helper_invocation:
            continue;
         default:
            break;
         }
         ok = false;
         snprintf(reason, GP_REASON, "unsupported intrinsic %s", nir_intrinsic_infos[op].name);
      }
      if (!ok)
         break;
   }
   /* Both workgroup id sources only ever meet in one sum, which the
    * replacement reproduces exactly. */
   if (ok && wg_raw) {
      ok = false;
      nir_foreach_use_including_if(use, wg_raw) {
         nir_instr *user = nir_src_is_if(use) ? NULL : nir_src_use_instr(use);
         nir_alu_instr *add = user && user->type == nir_instr_type_alu ? nir_instr_as_alu(user) : NULL;
         nir_def *other;
         if (!add || add->op != nir_op_iadd)
            continue;
         other = add->src[0].src.ssa == wg_raw ? add->src[1].src.ssa : add->src[0].src.ssa;
         if (other == wg_base)
            ok = true;
      }
   }
   if (ok && wg_base) {
      nir_foreach_use_including_if(use, wg_base) {
         nir_instr *user = nir_src_is_if(use) ? NULL : nir_src_use_instr(use);
         nir_alu_instr *add = user && user->type == nir_instr_type_alu ? nir_instr_as_alu(user) : NULL;
         if (!add || add->op != nir_op_iadd ||
             (add->src[0].src.ssa != wg_raw && add->src[1].src.ssa != wg_raw))
            ok = false;
      }
   }
   if (ok && (!a_loads || !b_loads || !c_stores || !products || !sums)) {
      ok = false;
      snprintf(reason, GP_REASON, "not a matrix multiply (a=%u b=%u c=%u mul=%u add=%u)", a_loads, b_loads,
               c_stores, products, sums);
   }
   if (ok && (tile_n_c != tile_n || tile_m_c != tile_m)) {
      ok = false;
      snprintf(reason, GP_REASON, "tile mismatch A/B %ux%u vs C %ux%u", tile_n, tile_m, tile_n_c, tile_m_c);
   }
   if (ok && (nir->info.workgroup_size[1] != 1 || nir->info.workgroup_size[2] != 1 ||
              nir->info.workgroup_size_variable)) {
      ok = false;
      snprintf(reason, GP_REASON, "local size is not (threads, 1, 1)");
   }
   if (ok && !piano_gemm_configure(tile_n, tile_m, nir->info.workgroup_size[0], cfg)) {
      ok = false;
      snprintf(reason, GP_REASON, "tile %ux%u on %u threads has no register blocking", tile_n, tile_m,
               nir->info.workgroup_size[0]);
   }
   free(ctx.memo);
   return ok;
}
