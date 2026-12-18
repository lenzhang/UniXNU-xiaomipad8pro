/* SPDX-License-Identifier: MIT */
/* Host NIR interpreter sweep for constant integer division & modulo on A830.
 *
 * Builds NIR compute shaders for udiv, umod, idiv, imod, and irem across:
 *   - constants 1..1024 and 2^k +/- 1 (plus 2^k, and negative constants for signed ops),
 *   - operand ranges < 2^8 (mask, ushr, overflowing imul+ushr, and sext for signed),
 *     < 2^16 (mask, ushr, and sext for signed), and full 16-bit / 32-bit,
 *   - 16-bit and 32-bit integer types,
 *   - plus the AIR-lowered (t > threshold ? (t >> 24) + (256 - C) : (t >> 24)) & 0xFF
 *     pattern produced by Metal's LLVM frontend for ((x * odd_const) >> 24) % C.
 *
 * Every shader runs through the real A830 NIR pipeline:
 *   ir3_finalize_nir (ir3_optimize_loop -> nir_opt_idiv_const -> nir_lower_idiv ->
 *                     ir3_optimize_loop including nir_opt_uub)
 *   + post-finalize nir_opt_uub(.opt_imul = true) + ir3_optimize_loop + nir_opt_algebraic_late
 * and is then evaluated bit-exactly via Mesa's nir_eval_const_opcode() against the
 * exact mathematical specification for each operation.
 */

#include "PianoGpuInputs.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_constant_expressions.h"
#include "freedreno/common/freedreno_dev_info.h"
#include "freedreno/ir3/ir3_compiler.h"
#include "freedreno/ir3/ir3_nir.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                               \
   do {                                                                           \
      if (!(cond)) {                                                              \
         fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
         abort();                                                                 \
      }                                                                           \
   } while (0)

enum sweep_op {
   OP_UDIV = 0,
   OP_UMOD,
   OP_IDIV,
   OP_IMOD,
   OP_IREM,
   OP_COUNT
};

static const char *
op_name(enum sweep_op op)
{
   switch (op) {
   case OP_UDIV: return "udiv";
   case OP_UMOD: return "umod";
   case OP_IDIV: return "idiv";
   case OP_IMOD: return "imod";
   case OP_IREM: return "irem";
   default: return "?";
   }
}

static bool
op_is_signed(enum sweep_op op)
{
   return op == OP_IDIV || op == OP_IMOD || op == OP_IREM;
}

static nir_op
op_to_nir(enum sweep_op op)
{
   switch (op) {
   case OP_UDIV: return nir_op_udiv;
   case OP_UMOD: return nir_op_umod;
   case OP_IDIV: return nir_op_idiv;
   case OP_IMOD: return nir_op_imod;
   case OP_IREM: return nir_op_irem;
   default: abort();
   }
}

enum range_kind {
   RANGE_U8_AND = 0,   /* x & 0xff              -> [0, 255] */
   RANGE_U8_SHR,       /* x >> (bits - 8)       -> [0, 255] */
   RANGE_U8_IMUL_SHR,  /* (x * ODD) >> (bits-8) -> [0, 255] via overflowing imul */
   RANGE_S8_SEXT,      /* (x << (bits-8)) >>s (bits-8) -> [-128, 127] */
   RANGE_U16_AND,      /* x & 0xffff (32-bit)   -> [0, 65535] */
   RANGE_U16_SHR,      /* x >> 16 (32-bit)      -> [0, 65535] */
   RANGE_S16_SEXT,     /* (x << 16) >>s 16 (32-bit) -> [-32768, 32767] */
   RANGE_FULL,         /* full 16-bit or 32-bit */
   RANGE_COUNT
};

static const char *
range_name(enum range_kind r)
{
   switch (r) {
   case RANGE_U8_AND:      return "u8_and";
   case RANGE_U8_SHR:      return "u8_shr";
   case RANGE_U8_IMUL_SHR: return "u8_imul_shr";
   case RANGE_S8_SEXT:     return "s8_sext";
   case RANGE_U16_AND:     return "u16_and";
   case RANGE_U16_SHR:     return "u16_shr";
   case RANGE_S16_SEXT:    return "s16_sext";
   case RANGE_FULL:        return "full";
   default: return "?";
   }
}

static bool
range_applicable(enum sweep_op op, unsigned bit_size, enum range_kind r)
{
   if (bit_size == 16 && (r == RANGE_U16_AND || r == RANGE_U16_SHR || r == RANGE_S16_SEXT))
      return false;
   if (!op_is_signed(op) && (r == RANGE_S8_SEXT || r == RANGE_S16_SEXT))
      return false;
   return true;
}

/* Constants for RANGE_U8_IMUL_SHR: odd constants whose naive UUB
 * (max / C) * C is strictly below 0xFDFFFFFF / 0xFDFF. */
static const uint32_t kOddMul32 = 0x297A2D39u;
static const uint16_t kOddMul16 = 0x2D39u;

static uint32_t
modinv32(uint32_t a)
{
   uint32_t inv = 1u;
   for (int i = 0; i < 5; ++i)
      inv *= 2u - a * inv;
   return inv;
}

static uint16_t
modinv16(uint16_t a)
{
   return (uint16_t)modinv32(a);
}

static uint32_t kOddMul32Inv;
static uint16_t kOddMul16Inv;

static uint32_t
apply_range_cpu(uint32_t raw, unsigned bit_size, enum range_kind r)
{
   uint32_t mask = bit_size == 16 ? 0xFFFFu : 0xFFFFFFFFu;
   uint32_t x = raw & mask;
   switch (r) {
   case RANGE_U8_AND:
      return x & 0xFFu;
   case RANGE_U8_SHR:
      return x >> (bit_size - 8);
   case RANGE_U8_IMUL_SHR:
      if (bit_size == 32)
         return (uint32_t)(x * kOddMul32) >> 24;
      else
         return (uint16_t)((uint16_t)x * kOddMul16) >> 8;
   case RANGE_S8_SEXT: {
      int32_t s = (int8_t)(x & 0xFFu);
      return (uint32_t)s & mask;
   }
   case RANGE_U16_AND:
      return x & 0xFFFFu;
   case RANGE_U16_SHR:
      return x >> 16;
   case RANGE_S16_SEXT: {
      int32_t s = (int16_t)(x & 0xFFFFu);
      return (uint32_t)s & mask;
   }
   case RANGE_FULL:
      return x;
   default:
      abort();
   }
}

static nir_def *
apply_range_nir(nir_builder *b, nir_def *raw, unsigned bit_size, enum range_kind r)
{
   switch (r) {
   case RANGE_U8_AND:
      return nir_iand_imm(b, raw, 0xFFu);
   case RANGE_U8_SHR:
      return nir_ushr_imm(b, raw, bit_size - 8);
   case RANGE_U8_IMUL_SHR: {
      uint32_t c = bit_size == 32 ? kOddMul32 : kOddMul16;
      nir_def *t = nir_imul_imm(b, raw, c);
      return nir_ushr_imm(b, t, bit_size - 8);
   }
   case RANGE_S8_SEXT:
      return nir_ishr_imm(b, nir_ishl_imm(b, raw, bit_size - 8), bit_size - 8);
   case RANGE_U16_AND:
      return nir_iand_imm(b, raw, 0xFFFFu);
   case RANGE_U16_SHR:
      return nir_ushr_imm(b, raw, 16);
   case RANGE_S16_SEXT:
      return nir_ishr_imm(b, nir_ishl_imm(b, raw, 16), 16);
   case RANGE_FULL:
      return raw;
   default:
      abort();
   }
}

static int64_t
sign_extend_val(uint32_t v, unsigned bit_size)
{
   if (bit_size == 16)
      return (int64_t)(int16_t)(uint16_t)v;
   return (int64_t)(int32_t)v;
}

static bool
eval_reference(enum sweep_op op, unsigned bit_size, uint32_t n_bits, int64_t d_val,
               uint32_t *out)
{
   uint32_t mask = bit_size == 16 ? 0xFFFFu : 0xFFFFFFFFu;
   int64_t int_min = bit_size == 16 ? INT16_MIN : INT32_MIN;

   if (!op_is_signed(op)) {
      uint64_t n = n_bits & mask;
      uint64_t d = (uint64_t)d_val & mask;
      if (d == 0)
         return false;
      uint64_t r = (op == OP_UDIV) ? (n / d) : (n % d);
      *out = (uint32_t)r & mask;
      return true;
   }

   int64_t n = sign_extend_val(n_bits, bit_size);
   int64_t d = d_val;
   if (d == 0 || (n == int_min && d == -1))
      return false;

   int64_t r = 0;
   if (op == OP_IDIV) {
      r = n / d;
   } else if (op == OP_IREM) {
      r = n % d;
   } else { /* OP_IMOD: SPIR-V OpSMod / NIR nir_op_imod */
      int64_t rem = n % d;
      if (rem == 0 || ((n >= 0) == (d >= 0)))
         r = rem;
      else
         r = rem + d;
   }
   *out = (uint32_t)r & mask;
   return true;
}

/* Exact NIR interpreter using nir_eval_const_opcode(). */
enum { MAX_BATCH = 64, OUT_STRIDE = 4 };

struct nir_interp {
   nir_shader *shader;
   nir_function_impl *impl;
   nir_const_value (*ssa)[NIR_MAX_VEC_COMPONENTS];
   unsigned ssa_cap;
   uint32_t input_raw;
   unsigned input_bit_size;
   uint8_t out_bytes[MAX_BATCH * OUT_STRIDE];
   bool out_written[MAX_BATCH];
};

static void
eval_block_list(struct nir_interp *st, struct exec_list *cf_list, const nir_block **prev_block);

static void
eval_block(struct nir_interp *st, nir_block *block, const nir_block **prev_block)
{
   nir_foreach_instr (instr, block) {
      switch (instr->type) {
      case nir_instr_type_load_const: {
         nir_load_const_instr *lc = nir_instr_as_load_const(instr);
         for (unsigned c = 0; c < lc->def.num_components; ++c)
            st->ssa[lc->def.index][c] = lc->value[c];
         break;
      }
      case nir_instr_type_undef: {
         nir_undef_instr *u = nir_instr_as_undef(instr);
         memset(st->ssa[u->def.index], 0, sizeof(st->ssa[u->def.index]));
         break;
      }
      case nir_instr_type_phi: {
         nir_phi_instr *phi = nir_instr_as_phi(instr);
         bool found = false;
         nir_foreach_phi_src (psrc, phi) {
            if (psrc->pred == *prev_block) {
               memcpy(st->ssa[phi->def.index], st->ssa[psrc->src.ssa->index],
                      sizeof(st->ssa[phi->def.index]));
               found = true;
               break;
            }
         }
         CHECK(found);
         break;
      }
      case nir_instr_type_alu: {
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         nir_const_value src[NIR_ALU_MAX_INPUTS][NIR_MAX_VEC_COMPONENTS];
         nir_const_value *srcs[NIR_ALU_MAX_INPUTS];
         unsigned bit_size = 0;
         if (!nir_alu_type_get_type_size(nir_op_infos[alu->op].output_type))
            bit_size = alu->def.bit_size;

         const unsigned n_in = nir_op_infos[alu->op].num_inputs;
         for (unsigned i = 0; i < n_in; ++i) {
            if (bit_size == 0 &&
                !nir_alu_type_get_type_size(nir_op_infos[alu->op].input_types[i]))
               bit_size = alu->src[i].src.ssa->bit_size;
            const unsigned ncomp = nir_ssa_alu_instr_src_components(alu, i);
            const unsigned idx = alu->src[i].src.ssa->index;
            for (unsigned j = 0; j < ncomp; ++j)
               src[i][j] = st->ssa[idx][alu->src[i].swizzle[j]];
            srcs[i] = src[i];
         }
         if (bit_size == 0)
            bit_size = 32;

         memset(st->ssa[alu->def.index], 0, sizeof(st->ssa[alu->def.index]));
         nir_eval_const_opcode(alu->op, st->ssa[alu->def.index], NULL,
                               alu->def.num_components, bit_size, srcs,
                               st->shader->info.float_controls_execution_mode);
         break;
      }
      case nir_instr_type_intrinsic: {
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic == nir_intrinsic_load_ssbo) {
            memset(st->ssa[intr->def.index], 0, sizeof(st->ssa[intr->def.index]));
            if (intr->def.bit_size == 16)
               st->ssa[intr->def.index][0].u16 = (uint16_t)st->input_raw;
            else
               st->ssa[intr->def.index][0].u32 = st->input_raw;
         } else if (intr->intrinsic == nir_intrinsic_store_ssbo) {
            const unsigned val_idx = intr->src[0].ssa->index;
            const unsigned val_bits = intr->src[0].ssa->bit_size;
            const unsigned byte_off = st->ssa[intr->src[2].ssa->index][0].u32;
            const unsigned wrmask = nir_intrinsic_write_mask(intr);
            const unsigned elem_bytes = val_bits / 8;
            for (unsigned c = 0; c < intr->num_components; ++c) {
               if (!(wrmask & (1u << c)))
                  continue;
               const unsigned off = byte_off + c * elem_bytes;
               CHECK(off + elem_bytes <= sizeof(st->out_bytes));
               uint64_t bits = 0;
               if (val_bits == 8)
                  bits = st->ssa[val_idx][c].u8;
               else if (val_bits == 16)
                  bits = st->ssa[val_idx][c].u16;
               else if (val_bits == 32)
                  bits = st->ssa[val_idx][c].u32;
               else if (val_bits == 64)
                  bits = st->ssa[val_idx][c].u64;
               else
                  abort();
               memcpy(st->out_bytes + off, &bits, elem_bytes);
               st->out_written[off / OUT_STRIDE] = true;
            }
         } else {
            fprintf(stderr, "Unhandled intrinsic %s\n",
                    nir_intrinsic_infos[intr->intrinsic].name);
            nir_print_shader(st->shader, stderr);
            abort();
         }
         break;
      }
      default:
         fprintf(stderr, "Unhandled instr type %d\n", instr->type);
         abort();
      }
   }
   *prev_block = block;
}

static void
eval_block_list(struct nir_interp *st, struct exec_list *cf_list, const nir_block **prev_block)
{
   foreach_list_typed (nir_cf_node, node, node, cf_list) {
      if (node->type == nir_cf_node_block) {
         eval_block(st, nir_cf_node_as_block(node), prev_block);
      } else if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);
         bool cond = st->ssa[nif->condition.ssa->index][0].b;
         if (cond)
            eval_block_list(st, &nif->then_list, prev_block);
         else
            eval_block_list(st, &nif->else_list, prev_block);
      } else {
         fprintf(stderr, "Unhandled CF node type %d\n", node->type);
         abort();
      }
   }
}

static void
run_nir_interp(struct nir_interp *st, uint32_t input_raw)
{
   st->input_raw = input_raw;
   memset(st->out_bytes, 0, sizeof(st->out_bytes));
   memset(st->out_written, 0, sizeof(st->out_written));
   const nir_block *prev = NULL;
   eval_block_list(st, &st->impl->body, &prev);
}

static uint32_t
read_interp_slot(const struct nir_interp *st, unsigned slot, unsigned bit_size)
{
   CHECK(st->out_written[slot]);
   if (bit_size == 16) {
      uint16_t v = 0;
      memcpy(&v, st->out_bytes + slot * OUT_STRIDE, 2);
      return v;
   }
   uint32_t v = 0;
   memcpy(&v, st->out_bytes + slot * OUT_STRIDE, 4);
   return v;
}

/* Optimize shader using the exact A830 NIR pass pipeline (ir3_finalize_nir +
 * post-finalize nir_opt_uub(.opt_imul = true) + ir3_optimize_loop + late algebraic). */
static void
optimize_a830_nir(struct ir3_compiler *compiler, nir_shader *s)
{
   struct ir3_shader_nir_options nir_opts = {0};
   ir3_finalize_nir(compiler, &nir_opts, s);

   /* Also run the ir3_nir_lower_variant UUB-with-opt_imul + late-algebraic stage
    * so umul_16x16 / umul24 / imul24 and late algebraic folds are checked too. */
   struct ir3_optimize_options late_uub = {
      .opt_uub_options = {
         .opt_imul = true,
      },
   };
   if (nir_opt_uub(s, &late_uub.opt_uub_options))
      ir3_optimize_loop(compiler, &late_uub, s);

   bool more = true;
   while (more) {
      more = nir_opt_algebraic_late(s);
      nir_opt_constant_folding(s);
      nir_opt_copy_prop(s);
      nir_opt_dce(s);
      nir_opt_cse(s);
   }
   nir_index_ssa_defs(nir_shader_get_entrypoint(s));
}

/* Build the constant list for a given (signedness, bit_size):
 * 1..1024 and 2^k - 1, 2^k, 2^k + 1 (plus negatives and INT_MIN for signed). */
static size_t
build_constants(bool is_signed, unsigned bit_size, int64_t *out, size_t cap)
{
   size_t n = 0;
   int64_t max_pos = is_signed ? (bit_size == 16 ? INT16_MAX : INT32_MAX)
                               : (bit_size == 16 ? (int64_t)UINT16_MAX : (int64_t)UINT32_MAX);
   int64_t min_neg = is_signed ? (bit_size == 16 ? INT16_MIN : INT32_MIN) : 1;

   /* helper to push unique value within [min_neg, max_pos] excluding 0 */
   #define PUSH_C(val)                                               \
      do {                                                           \
         int64_t _v = (val);                                         \
         if (_v != 0 && _v >= min_neg && _v <= max_pos) {            \
            bool _dup = false;                                       \
            for (size_t _i = 0; _i < n; ++_i)                        \
               if (out[_i] == _v) { _dup = true; break; }            \
            if (!_dup) { CHECK(n < cap); out[n++] = _v; }            \
         }                                                           \
      } while (0)

   for (int64_t c = 1; c <= 1024; ++c)
      PUSH_C(c);
   for (unsigned k = 1; k <= bit_size; ++k) {
      int64_t p = (int64_t)1ULL << k;
      PUSH_C(p - 1);
      PUSH_C(p);
      PUSH_C(p + 1);
   }
   if (is_signed) {
      for (int64_t c = 1; c <= 1024; ++c)
         PUSH_C(-c);
      for (unsigned k = 1; k <= bit_size; ++k) {
         int64_t p = (int64_t)1ULL << k;
         PUSH_C(-(p - 1));
         PUSH_C(-p);
         PUSH_C(-(p + 1));
      }
      PUSH_C(min_neg);
   }
   #undef PUSH_C
   return n;
}

/* Build deterministic test inputs for a (bit_size, range_kind, batch of constants). */
static size_t
build_inputs(unsigned bit_size, enum range_kind r, const int64_t *consts, size_t n_consts,
             uint32_t *out, size_t cap)
{
   size_t n = 0;
   uint32_t mask = bit_size == 16 ? 0xFFFFu : 0xFFFFFFFFu;

   #define PUSH_IN(val)                       \
      do {                                    \
         if (n < cap)                         \
            out[n++] = (uint32_t)(val) & mask; \
      } while (0)

   if (r == RANGE_U8_AND) {
      for (uint32_t v = 0; v < 256; ++v)
         PUSH_IN(v | (0xABCD0000u & mask));
      return n;
   }
   if (r == RANGE_U8_SHR) {
      unsigned sh = bit_size - 8;
      for (uint32_t v = 0; v < 256; ++v)
         PUSH_IN((v << sh) | ((v * 131u) & ((1u << sh) - 1u)));
      return n;
   }
   if (r == RANGE_U8_IMUL_SHR) {
      /* Choose raw x so that (x * ODD) >> (bit_size - 8) hits EVERY value 0..255,
       * testing both low=0 and low=all-ones (maximal wrap boundary). */
      for (uint32_t v = 0; v < 256; ++v) {
         if (bit_size == 32) {
            uint32_t t0 = v << 24;
            uint32_t t1 = (v << 24) | 0x00FFFFFFu;
            PUSH_IN(t0 * kOddMul32Inv);
            PUSH_IN(t1 * kOddMul32Inv);
         } else {
            uint16_t t0 = (uint16_t)(v << 8);
            uint16_t t1 = (uint16_t)((v << 8) | 0xFFu);
            PUSH_IN((uint16_t)(t0 * kOddMul16Inv));
            PUSH_IN((uint16_t)(t1 * kOddMul16Inv));
         }
      }
      return n;
   }
   if (r == RANGE_S8_SEXT) {
      for (uint32_t v = 0; v < 256; ++v)
         PUSH_IN(v);
      return n;
   }

   /* For < 2^16 and full ranges: rich set of edge/boundary values + PRNG samples. */
   const uint32_t fixed[] = {
      0u, 1u, 2u, 3u, 4u, 5u, 7u, 8u, 15u, 16u, 127u, 128u, 129u,
      253u, 254u, 255u, 256u, 257u, 511u, 512u, 513u, 1023u, 1024u, 1025u,
      0x7FFEu, 0x7FFFu, 0x8000u, 0x8001u, 0xFFFEu, 0xFFFFu,
      0x10000u, 0x10001u, 0x7FFFFFFEu, 0x7FFFFFFFu, 0x80000000u, 0x80000001u,
      0xFFFFFFFEu, 0xFFFFFFFFu,
      (uint32_t)-1, (uint32_t)-2, (uint32_t)-3, (uint32_t)-5, (uint32_t)-7,
      (uint32_t)-127, (uint32_t)-128, (uint32_t)-254, (uint32_t)-255, (uint32_t)-256,
      (uint32_t)-1023, (uint32_t)-1024, (uint32_t)-32767, (uint32_t)-32768,
   };
   unsigned sh = (r == RANGE_U16_SHR) ? 16 : 0;
   for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); ++i) {
      uint32_t v = fixed[i];
      PUSH_IN(sh ? (v << sh) | 0x5A5Au : v);
   }
   /* Powers of two +/- 1 */
   for (unsigned k = 1; k < bit_size; ++k) {
      uint32_t p = 1u << k;
      PUSH_IN(sh ? ((p - 1) << sh) : (p - 1));
      PUSH_IN(sh ? (p << sh) : p);
      PUSH_IN(sh ? ((p + 1) << sh) : (p + 1));
   }
   /* Multiples of a few batch constants: c-1, c, c+1, -c-1, -c, -c+1 */
   for (size_t i = 0; i < n_consts; i += 7) {
      int64_t c = consts[i];
      for (int delta = -1; delta <= 1; ++delta) {
         uint32_t pos = (uint32_t)(c + delta);
         uint32_t neg = (uint32_t)(-c + delta);
         PUSH_IN(sh ? (pos << sh) : pos);
         PUSH_IN(sh ? (neg << sh) : neg);
      }
   }
   /* Deterministic xorshift32 samples */
   uint32_t rng = 0x12345678u ^ (bit_size * 17u) ^ ((uint32_t)r * 257u);
   for (int i = 0; i < 64; ++i) {
      rng ^= rng << 13;
      rng ^= rng >> 17;
      rng ^= rng << 5;
      PUSH_IN(rng);
   }
   #undef PUSH_IN
   return n;
}

struct failure_summary {
   uint64_t total_cases;
   uint64_t failed_cases;
   int64_t first_const;
   uint32_t first_input;
   uint32_t first_expected;
   uint32_t first_actual;
   int64_t sample_consts[8];
   unsigned sample_const_count;
   bool printed_nir;
};

static void
verify_single_and_maybe_dump(struct ir3_compiler *compiler, enum sweep_op op,
                             unsigned bit_size, enum range_kind r, int64_t c,
                             uint32_t bad_raw, bool dump_nir)
{
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE, ir3_get_compiler_options(compiler), "single");
   nir_def *raw = nir_load_ssbo(&b, 1, bit_size, nir_imm_int(&b, 0), nir_imm_int(&b, 0),
                                .align_mul = bit_size / 8);
   nir_def *n = apply_range_nir(&b, raw, bit_size, r);
   nir_def *d = nir_imm_intN_t(&b, c, bit_size);
   nir_def *res = nir_build_alu2(&b, op_to_nir(op), n, d);
   nir_store_ssbo(&b, res, nir_imm_int(&b, 1), nir_imm_int(&b, 0),
                  .write_mask = 1, .align_mul = bit_size / 8);

   optimize_a830_nir(compiler, b.shader);

   struct nir_interp st = {0};
   st.shader = b.shader;
   st.impl = nir_shader_get_entrypoint(b.shader);
   st.ssa_cap = st.impl->ssa_alloc + 1;
   st.ssa = calloc(st.ssa_cap, sizeof(*st.ssa));
   CHECK(st.ssa != NULL);

   run_nir_interp(&st, bad_raw);
   uint32_t actual = read_interp_slot(&st, 0, bit_size);
   uint32_t expected = 0;
   uint32_t n_cpu = apply_range_cpu(bad_raw, bit_size, r);
   CHECK(eval_reference(op, bit_size, n_cpu, c, &expected));
   CHECK(actual != expected); /* Confirm standalone single-op shader reproduces the mismatch! */

   if (dump_nir) {
      fprintf(stderr, "--- Standalone NIR for %s%u[%s] d=%" PRId64 " (n=0x%x exp=0x%x act=0x%x) ---\n",
              op_name(op), bit_size, range_name(r), c, n_cpu, expected, actual);
      nir_print_shader(b.shader, stderr);
      fprintf(stderr, "--- End standalone NIR ---\n");
   }
   free(st.ssa);
   ralloc_free(b.shader);
}

/* Sweep the AIR-lowered pattern:
 *   t = raw * ODD_MUL
 *   hi = t >> (bits - 8)
 *   q = (t > thresh) where thresh = ((C << (bits - 8)) - 1)
 *   r = ((q ? (hi + (256 - C)) : hi) & 0xFF) + 1
 * This is the exact pattern LLVM emits for 1 + (((raw * ODD_MUL) >> (bits - 8)) % C)
 * when 129 <= C <= 255. Without acdc92ace4fe, nir_opt_uub folds q to false for
 * every C > (uub(t) >> (bits - 8)) (e.g., C in 249..255 for 0x297A2D39u). */
static uint64_t
sweep_air_lowered_wrap(struct ir3_compiler *compiler, unsigned bit_size, bool verbose)
{
   uint64_t fails = 0;
   uint64_t checks = 0;
   const uint32_t odd = bit_size == 32 ? kOddMul32 : kOddMul16;
   const uint32_t odd_inv = bit_size == 32 ? kOddMul32Inv : kOddMul16Inv;
   const unsigned sh = bit_size - 8;

   for (uint32_t c_start = 129; c_start <= 255; c_start += MAX_BATCH) {
      uint32_t c_end = c_start + MAX_BATCH - 1;
      if (c_end > 255)
         c_end = 255;
      uint32_t count = c_end - c_start + 1;

      nir_builder b = nir_builder_init_simple_shader(
         MESA_SHADER_COMPUTE, ir3_get_compiler_options(compiler), "air_wrap");
      nir_def *raw = nir_load_ssbo(&b, 1, bit_size, nir_imm_int(&b, 0), nir_imm_int(&b, 0),
                                   .align_mul = bit_size / 8);
      nir_def *t = nir_imul_imm(&b, raw, odd);
      nir_def *hi = nir_ushr_imm(&b, t, sh);
      for (uint32_t i = 0; i < count; ++i) {
         uint32_t c = c_start + i;
         uint32_t thresh = (c << sh) - 1u;
         nir_def *q = nir_ult(&b, nir_imm_intN_t(&b, thresh, bit_size), t);
         nir_def *adj = nir_iadd_imm(&b, hi, 256u - c);
         nir_def *sel = nir_bcsel(&b, q, adj, hi);
         nir_def *rem = nir_iand_imm(&b, sel, 0xFFu);
         nir_def *res = nir_iadd_imm(&b, rem, 1u);
         nir_store_ssbo(&b, res, nir_imm_int(&b, 1), nir_imm_int(&b, i * OUT_STRIDE),
                        .write_mask = 1, .align_mul = bit_size / 8);
      }

      optimize_a830_nir(compiler, b.shader);

      struct nir_interp st = {0};
      st.shader = b.shader;
      st.impl = nir_shader_get_entrypoint(b.shader);
      st.ssa_cap = st.impl->ssa_alloc + 1;
      st.ssa = calloc(st.ssa_cap, sizeof(*st.ssa));
      CHECK(st.ssa != NULL);

      for (uint32_t v = 0; v < 256; ++v) {
         uint32_t raw_in = bit_size == 32 ? ((v << 24) * odd_inv)
                                          : (uint16_t)(((uint16_t)(v << 8)) * (uint16_t)odd_inv);
         run_nir_interp(&st, raw_in);
         for (uint32_t i = 0; i < count; ++i) {
            uint32_t c = c_start + i;
            uint32_t exp = 1u + (v % c);
            uint32_t act = read_interp_slot(&st, i, bit_size);
            ++checks;
            if (act != exp) {
               if (verbose && fails < 5)
                  fprintf(stderr, "FAIL air_wrap%u c=%u v=%u exp=%u act=%u\n",
                          bit_size, c, v, exp, act);
               ++fails;
            }
         }
      }
      free(st.ssa);
      ralloc_free(b.shader);
   }
   printf("air_lowered_wrap%u (C=129..255, v=0..255): checks=%" PRIu64 " fail=%" PRIu64 "\n",
          bit_size, checks, fails);
   return fails;
}

int
main(int argc, char **argv)
{
   bool report_only = false;
   bool dump_nir = false;
   for (int i = 1; i < argc; ++i) {
      if (strcmp(argv[i], "--report") == 0)
         report_only = true;
      else if (strcmp(argv[i], "--dump-nir") == 0)
         dump_nir = true;
   }

   /* Compute and verify our modular inverses before sweeping. */
   kOddMul32Inv = modinv32(kOddMul32);
   kOddMul16Inv = modinv16(kOddMul16);
   CHECK((uint32_t)(kOddMul32 * kOddMul32Inv) == 1u);
   CHECK((uint16_t)(kOddMul16 * kOddMul16Inv) == 1u);

   glsl_type_singleton_init_or_ref();
   const struct fd_dev_id id = { .chip_id = PIANO_GPU_CHIP_ID };
   const struct fd_dev_info info = fd_dev_info(&id);
   const struct ir3_compiler_options compiler_options = {
      .push_ubo_with_preamble = info.props.load_shader_consts_via_preamble,
      .disable_cache = true,
      .bindless_fb_read_descriptor = -1,
      .bindless_fb_read_slot = -1,
      .storage_16bit = info.props.storage_16bit,
      .storage_8bit = info.props.storage_8bit,
   };
   struct ir3_compiler *compiler = ir3_compiler_create(NULL, &id, &info, &compiler_options);
   CHECK(compiler != NULL);

   uint64_t wrap_fails = 0;
   wrap_fails += sweep_air_lowered_wrap(compiler, 32, true);
   wrap_fails += sweep_air_lowered_wrap(compiler, 16, true);

   uint64_t grand_cases = 0;
   uint64_t grand_evals = 0;
   uint64_t grand_fail_cases = 0;
   uint64_t fixed_domain_fail_cases = wrap_fails;

   static int64_t consts[2300];
   static uint32_t inputs[1024];

   const unsigned bit_sizes[2] = { 16, 32 };
   for (unsigned bi = 0; bi < 2; ++bi) {
      unsigned bit_size = bit_sizes[bi];
      for (enum sweep_op op = 0; op < OP_COUNT; ++op) {
         size_t n_consts = build_constants(op_is_signed(op), bit_size, consts,
                                           sizeof(consts) / sizeof(consts[0]));
         for (enum range_kind r = 0; r < RANGE_COUNT; ++r) {
            if (!range_applicable(op, bit_size, r))
               continue;

            struct failure_summary fs = {0};

            for (size_t off = 0; off < n_consts; off += MAX_BATCH) {
               size_t batch = n_consts - off;
               if (batch > MAX_BATCH)
                  batch = MAX_BATCH;

               nir_builder b = nir_builder_init_simple_shader(
                  MESA_SHADER_COMPUTE, ir3_get_compiler_options(compiler), "sweep");
               nir_def *raw = nir_load_ssbo(&b, 1, bit_size, nir_imm_int(&b, 0),
                                            nir_imm_int(&b, 0), .align_mul = bit_size / 8);
               nir_def *n = apply_range_nir(&b, raw, bit_size, r);

               for (size_t i = 0; i < batch; ++i) {
                  nir_def *d = nir_imm_intN_t(&b, consts[off + i], bit_size);
                  nir_def *res = nir_build_alu2(&b, op_to_nir(op), n, d);
                  nir_store_ssbo(&b, res, nir_imm_int(&b, 1),
                                 nir_imm_int(&b, (uint32_t)(i * OUT_STRIDE)),
                                 .write_mask = 1, .align_mul = bit_size / 8);
               }

               optimize_a830_nir(compiler, b.shader);

               struct nir_interp st = {0};
               st.shader = b.shader;
               st.impl = nir_shader_get_entrypoint(b.shader);
               st.ssa_cap = st.impl->ssa_alloc + 1;
               st.ssa = calloc(st.ssa_cap, sizeof(*st.ssa));
               CHECK(st.ssa != NULL);

               size_t n_in = build_inputs(bit_size, r, consts + off, batch, inputs,
                                          sizeof(inputs) / sizeof(inputs[0]));
               bool slot_failed[MAX_BATCH] = {0};

               for (size_t j = 0; j < n_in; ++j) {
                  uint32_t raw_in = inputs[j];
                  uint32_t n_cpu = apply_range_cpu(raw_in, bit_size, r);
                  run_nir_interp(&st, raw_in);
                  for (size_t i = 0; i < batch; ++i) {
                     uint32_t exp = 0;
                     if (!eval_reference(op, bit_size, n_cpu, consts[off + i], &exp))
                        continue;
                     ++grand_evals;
                     uint32_t act = read_interp_slot(&st, (unsigned)i, bit_size);
                     if (act != exp && !slot_failed[i]) {
                        slot_failed[i] = true;
                        if (fs.failed_cases == 0) {
                           fs.first_const = consts[off + i];
                           fs.first_input = n_cpu;
                           fs.first_expected = exp;
                           fs.first_actual = act;
                        }
                        if (fs.sample_const_count < 8)
                           fs.sample_consts[fs.sample_const_count++] = consts[off + i];
                        ++fs.failed_cases;
                        /* Separate upstream Mesa 16-bit ishr UUB bug
                         * (e7dedf0780c7 / 15f28d15d5aa): only affects 16-bit
                         * signed ops when either the operand or quotient can
                         * be negative. */
                        bool known_16bit_ishr =
                           (bit_size == 16 && op_is_signed(op) &&
                            (r == RANGE_S8_SEXT || r == RANGE_FULL ||
                             (op == OP_IDIV && consts[off + i] < 0)));
                        if (!known_16bit_ishr)
                           ++fixed_domain_fail_cases;
                        if (!fs.printed_nir) {
                           verify_single_and_maybe_dump(compiler, op, bit_size, r,
                                                        consts[off + i], raw_in, dump_nir);
                           fs.printed_nir = true;
                        }
                     }
                  }
               }

               fs.total_cases += batch;
               free(st.ssa);
               ralloc_free(b.shader);
            }

            grand_cases += fs.total_cases;
            grand_fail_cases += fs.failed_cases;

            printf("%-5s %-2u %-12s consts=%4" PRIu64 " fail_consts=%4" PRIu64,
                   op_name(op), bit_size, range_name(r), fs.total_cases, fs.failed_cases);
            if (fs.failed_cases > 0) {
               printf("  first: d=%" PRId64 " n=0x%x exp=0x%x act=0x%x samples=[",
                      fs.first_const, fs.first_input, fs.first_expected, fs.first_actual);
               for (unsigned k = 0; k < fs.sample_const_count; ++k)
                  printf("%s%" PRId64, k ? "," : "", fs.sample_consts[k]);
               printf("]");
            }
            printf("\n");
         }
      }
   }

   printf("TOTAL: cases=%" PRIu64 " evals=%" PRIu64 " fail_cases=%" PRIu64
          " (fixed_domain_fail=%" PRIu64 ")\n",
          grand_cases, grand_evals, grand_fail_cases, fixed_domain_fail_cases);

   ralloc_free(compiler);
   glsl_type_singleton_decref();

   if (report_only)
      return 0;
   return fixed_domain_fail_cases == 0 ? 0 : 1;
}
