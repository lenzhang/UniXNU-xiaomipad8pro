/* SPDX-License-Identifier: MIT */
/* Host proof for the NIR, SPIR-V and ir3 fixes in mesa-ir3/0023 and later.
 *
 * Every case is a shader whose result is wrong when its fix is missing. A case
 * is evaluated for one invocation, bit-exactly with nir_eval_const_opcode(),
 * as imported and again after ir3_finalize_nir(), the pass pipeline of every
 * Direct compute and graphics stage. Both must equal the reference that the
 * case computes in C. The few ir3-only fixes are checked on the NIR or the
 * assembled program they change.
 *
 *   piano-mesa-backport-tests CASE          one built-in case
 *   piano-mesa-backport-tests CASE FILE     one SPIR-V case
 */
#include "PianoGpuInputs.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_constant_expressions.h"
#include "compiler/spirv/nir_spirv.h"
#include "freedreno/common/freedreno_dev_info.h"
#include "freedreno/ir3/ir3_compiler.h"
#include "freedreno/ir3/ir3_nir.h"
#include "freedreno/ir3/ir3_shader.h"
#include "freedreno/isa/ir3-isa.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                               \
   do {                                                                           \
      if (!(cond)) {                                                              \
         fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
         exit(1);                                                                 \
      }                                                                           \
   } while (0)

enum { WORDS = 64, MAX_LOOP = 4096 };
enum flow { FLOW_NEXT, FLOW_BREAK, FLOW_CONTINUE, FLOW_HALT };

struct machine {
   nir_shader *shader;
   nir_const_value (*ssa)[NIR_MAX_VEC_COMPONENTS];
   nir_const_value (*reg)[NIR_MAX_VEC_COMPONENTS]; /* by the decl_reg def index */
   nir_const_value **vars;                         /* by nir_variable::index */
   const nir_block *prev;
   uint32_t in[WORDS], out[WORDS];
   uint32_t id[3];                                 /* local invocation id */
};

static struct ir3_compiler *compiler;
static struct fd_dev_info dev_info;

static nir_builder
begin(const char *name)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE,
                                                  ir3_get_compiler_options(compiler), "%s", name);
   b.shader->info.workgroup_size[0] = 4;
   b.shader->info.workgroup_size[1] = 64;
   b.shader->info.workgroup_size[2] = 1;
   b.shader->info.num_ssbos = 2;
   return b;
}

static nir_def *
input(nir_builder *b, unsigned word)
{
   return nir_load_ssbo(b, 1, 32, nir_imm_int(b, 0), nir_imm_int(b, word * 4),
                        .access = ACCESS_NON_WRITEABLE, .align_mul = 4);
}

static void
output(nir_builder *b, unsigned word, nir_def *value)
{
   nir_store_ssbo(b, value, nir_imm_int(b, 1), nir_imm_int(b, word * 4),
                  .write_mask = nir_component_mask(value->num_components), .align_mul = 4);
}

/* ---- evaluator ---------------------------------------------------------- */

static uint64_t
word_value(const nir_const_value *v, unsigned bits)
{
   return bits == 1 ? v->b : bits == 8 ? v->u8 : bits == 16 ? v->u16 : bits == 32 ? v->u32 : v->u64;
}

static nir_const_value *
deref_storage(struct machine *m, nir_deref_instr *deref)
{
   if (deref->deref_type == nir_deref_type_var)
      return m->vars[deref->var->index];
   nir_const_value *parent = deref_storage(m, nir_deref_instr_parent(deref));
   if (deref->deref_type == nir_deref_type_struct) {
      const struct glsl_type *type = nir_deref_instr_parent(deref)->type;
      for (unsigned i = 0; i < deref->strct.index; ++i)
         parent += glsl_get_component_slots(glsl_get_struct_field(type, i));
      return parent;
   }
   CHECK(deref->deref_type == nir_deref_type_array);
   const uint32_t index = m->ssa[deref->arr.index.ssa->index][0].u32;
   CHECK(index < glsl_get_length(nir_deref_instr_parent(deref)->type));
   return parent + index * glsl_get_component_slots(deref->type);
}

static void
memory(const uint32_t *words, nir_def *def, nir_const_value *dst, uint32_t offset)
{
   for (unsigned c = 0; c < def->num_components; ++c) {
      const uint32_t byte = offset + c * def->bit_size / 8;
      CHECK(byte + def->bit_size / 8 <= WORDS * 4);
      dst[c].u64 = 0;
      memcpy(&dst[c], (const uint8_t *)words + byte, def->bit_size / 8);
   }
}

static void
intrinsic(struct machine *m, nir_intrinsic_instr *intr)
{
   nir_const_value *dst = nir_intrinsic_infos[intr->intrinsic].has_dest ? m->ssa[intr->def.index] : NULL;
#define SRC(i) (m->ssa[intr->src[i].ssa->index])
   switch (intr->intrinsic) {
   case nir_intrinsic_load_ssbo:
      memory(SRC(0)[0].u32 ? m->out : m->in, &intr->def, dst, SRC(1)[0].u32 << nir_intrinsic_offset_shift(intr));
      break;
   case nir_intrinsic_load_constant:
      for (unsigned c = 0; c < intr->def.num_components; ++c) {
         const uint32_t byte = nir_intrinsic_base(intr) + SRC(0)[0].u32 + c * intr->def.bit_size / 8;
         /* Reads outside the attached data are the defect: give them a value no case expects. */
         dst[c].u64 = 0xbadbadbadbadbadull;
         if (byte + intr->def.bit_size / 8 <= m->shader->constant_data_size)
            memcpy(&dst[c], (const uint8_t *)m->shader->constant_data + byte, intr->def.bit_size / 8);
      }
      break;
   case nir_intrinsic_store_ssbo: {
      const unsigned bytes = intr->src[0].ssa->bit_size / 8;
      const uint32_t offset = SRC(2)[0].u32 << nir_intrinsic_offset_shift(intr);
      CHECK(SRC(1)[0].u32 == 1);
      u_foreach_bit(c, nir_intrinsic_write_mask(intr)) {
         CHECK(offset + (c + 1) * bytes <= sizeof(m->out));
         memcpy((uint8_t *)m->out + offset + c * bytes, &SRC(0)[c], bytes);
      }
      break;
   }
   case nir_intrinsic_vulkan_resource_index:
      memset(dst, 0, sizeof(*m->ssa)); /* index, array element, offset */
      dst[0].u32 = nir_intrinsic_binding(intr);
      break;
   case nir_intrinsic_load_vulkan_descriptor:
      memcpy(dst, SRC(0), sizeof(*m->ssa));
      break;
   case nir_intrinsic_load_local_invocation_id:
      for (unsigned c = 0; c < 3; ++c)
         dst[c].u32 = m->id[c];
      break;
   case nir_intrinsic_load_local_invocation_index:
      dst[0].u32 = m->id[0] + 4 * m->id[1];
      break;
   case nir_intrinsic_decl_reg:
      break;
   case nir_intrinsic_load_reg:
      memcpy(dst, m->reg[intr->src[0].ssa->index], sizeof(*m->ssa));
      break;
   case nir_intrinsic_store_reg:
      u_foreach_bit(c, nir_intrinsic_write_mask(intr))
         m->reg[intr->src[1].ssa->index][c] = SRC(0)[c];
      break;
   case nir_intrinsic_load_deref:
      memcpy(dst, deref_storage(m, nir_src_as_deref(intr->src[0])),
             intr->def.num_components * sizeof(*dst));
      break;
   case nir_intrinsic_store_deref: {
      nir_const_value *to = deref_storage(m, nir_src_as_deref(intr->src[0]));
      u_foreach_bit(c, nir_intrinsic_write_mask(intr))
         to[c] = SRC(1)[c];
      break;
   }
   case nir_intrinsic_barrier:
      break;
   default:
      fprintf(stderr, "unhandled intrinsic %s\n", nir_intrinsic_infos[intr->intrinsic].name);
      exit(1);
   }
#undef SRC
}

static void
alu(struct machine *m, nir_alu_instr *instr)
{
   const nir_op_info *info = &nir_op_infos[instr->op];
   nir_const_value value[NIR_ALU_MAX_INPUTS][NIR_MAX_VEC_COMPONENTS];
   nir_const_value *srcs[NIR_ALU_MAX_INPUTS];
   unsigned bits = nir_alu_type_get_type_size(info->output_type) ? 0 : instr->def.bit_size;
   for (unsigned i = 0; i < info->num_inputs; ++i) {
      if (!bits && !nir_alu_type_get_type_size(info->input_types[i]))
         bits = instr->src[i].src.ssa->bit_size;
      for (unsigned c = 0; c < nir_ssa_alu_instr_src_components(instr, i); ++c)
         value[i][c] = m->ssa[instr->src[i].src.ssa->index][instr->src[i].swizzle[c]];
      srcs[i] = value[i];
   }
   nir_const_value dst[NIR_MAX_VEC_COMPONENTS] = {0};
   nir_eval_const_opcode(instr->op, dst, NULL, instr->def.num_components, bits ? bits : 32, srcs,
                         m->shader->info.float_controls_execution_mode);
   memcpy(m->ssa[instr->def.index], dst, sizeof(dst));
}

static enum flow
block(struct machine *m, nir_block *blk)
{
   /* Phis of one block read their sources in parallel. */
   nir_const_value next[256][NIR_MAX_VEC_COMPONENTS];
   unsigned phis = 0;
   nir_foreach_phi(phi, blk) {
      nir_phi_src *found = NULL;
      nir_foreach_phi_src(src, phi)
         if (src->pred == m->prev)
            found = src;
      CHECK(found);
      CHECK(phis < ARRAY_SIZE(next));
      memcpy(next[phis++], m->ssa[found->src.ssa->index], sizeof(next[0]));
   }
   phis = 0;
   nir_foreach_phi(phi, blk)
      memcpy(m->ssa[phi->def.index], next[phis++], sizeof(next[0]));
   m->prev = blk;
   nir_foreach_instr(instr, blk) {
      switch (instr->type) {
      case nir_instr_type_phi:
      case nir_instr_type_deref:
         break;
      case nir_instr_type_load_const:
         memcpy(m->ssa[nir_instr_as_load_const(instr)->def.index], nir_instr_as_load_const(instr)->value,
                nir_instr_as_load_const(instr)->def.num_components * sizeof(nir_const_value));
         break;
      case nir_instr_type_undef:
         memset(m->ssa[nir_instr_as_undef(instr)->def.index], 0, sizeof(*m->ssa));
         break;
      case nir_instr_type_alu:
         alu(m, nir_instr_as_alu(instr));
         break;
      case nir_instr_type_intrinsic:
         intrinsic(m, nir_instr_as_intrinsic(instr));
         break;
      case nir_instr_type_jump:
         switch (nir_instr_as_jump(instr)->type) {
         case nir_jump_break: return FLOW_BREAK;
         case nir_jump_continue: return FLOW_CONTINUE;
         case nir_jump_return:
         case nir_jump_halt: return FLOW_HALT;
         default: CHECK(!"jump type");
         }
      default:
         CHECK(!"instruction type");
      }
   }
   return FLOW_NEXT;
}

static enum flow
run(struct machine *m, struct exec_list *list)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      enum flow flow = FLOW_NEXT;
      if (node->type == nir_cf_node_block) {
         flow = block(m, nir_cf_node_as_block(node));
      } else if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);
         flow = run(m, m->ssa[nif->condition.ssa->index][0].b ? &nif->then_list : &nif->else_list);
      } else {
         nir_loop *loop = nir_cf_node_as_loop(node);
         unsigned trips = 0;
         do {
            CHECK(++trips < MAX_LOOP);
            flow = run(m, &loop->body);
            if (flow == FLOW_NEXT || flow == FLOW_CONTINUE)
               flow = run(m, &loop->continue_list);
         } while (flow == FLOW_NEXT || flow == FLOW_CONTINUE);
         if (flow == FLOW_BREAK)
            flow = FLOW_NEXT;
      }
      if (flow != FLOW_NEXT)
         return flow;
   }
   return FLOW_NEXT;
}

static void
evaluate(nir_shader *shader, struct machine *m)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(shader);
   nir_index_ssa_defs(impl);
   m->shader = shader;
   /* A read of a value whose definition did not run must not look right by chance. */
   const size_t bytes = impl->ssa_alloc * sizeof(*m->ssa);
   m->ssa = malloc(bytes);
   m->reg = malloc(bytes);
   memset(m->ssa, 0xa5, bytes);
   memset(m->reg, 0xa5, bytes);
   unsigned count = 0;
   nir_foreach_function_temp_variable(var, impl)
      var->index = count++;
   m->vars = calloc(count + 1, sizeof(*m->vars));
   nir_foreach_function_temp_variable(var, impl)
      m->vars[var->index] = calloc(glsl_get_component_slots(var->type) + 1, sizeof(nir_const_value));
   memset(m->out, 0, sizeof(m->out));
   m->prev = NULL;
   run(m, &impl->body);
   for (unsigned i = 0; i < count; ++i)
      free(m->vars[i]);
   free(m->vars);
   free(m->reg);
   free(m->ssa);
}

static bool
src_dominates(nir_src *src, void *data)
{
   nir_block *use = data;
   if (!nir_block_dominates(nir_def_block(src->ssa), use)) {
      fprintf(stderr, "%%%u is used in block %u, which its definition does not dominate\n",
              src->ssa->index, use->index);
      return false;
   }
   return true;
}

/* The release build of Mesa carries no nir_validate. */
static bool
ssa_is_valid(nir_shader *shader)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(shader);
   nir_index_ssa_defs(impl);
   nir_metadata_require(impl, nir_metadata_block_index | nir_metadata_dominance);
   bool ok = true;
   nir_foreach_block(blk, impl) {
      if (blk != nir_start_block(impl) && !blk->imm_dom)
         continue; /* unreachable */
      nir_foreach_instr(instr, blk) {
         if (instr->type == nir_instr_type_phi) {
            nir_foreach_phi_src(src, nir_instr_as_phi(instr))
               ok &= !src->pred->imm_dom || src_dominates(&src->src, src->pred);
         } else {
            ok &= nir_foreach_src(instr, src_dominates, blk);
         }
      }
      nir_if *nif = nir_block_get_following_if(blk);
      if (nif)
         ok &= src_dominates(&nif->condition, blk);
   }
   return ok;
}

/* ---- pipelines ---------------------------------------------------------- */

static void
finalize(nir_shader *shader)
{
   const struct ir3_shader_nir_options options = {0};
   ir3_finalize_nir(compiler, &options, shader);
}

typedef void (*reference_fn)(const uint32_t *in, const uint32_t *id, uint32_t *out);

static bool
same(const char *name, const char *stage, nir_shader *shader, const struct machine *start,
     const uint32_t *want, unsigned words)
{
   struct machine m = *start;
   evaluate(shader, &m);
   for (unsigned i = 0; i < words; ++i) {
      if (m.out[i] != want[i]) {
         fprintf(stderr, "%s (%s): word %u is 0x%08x, expected 0x%08x; in %u %u %u %u %u %u %u %u\n",
                 name, stage, i, m.out[i], want[i], m.in[0], m.in[1], m.in[2], m.in[3], m.in[4],
                 m.in[5], m.in[6], m.in[7]);
         return false;
      }
   }
   return true;
}

static bool
matches(const char *name, const char *stage, nir_shader *shader, reference_fn reference,
        const uint32_t (*inputs)[8], unsigned count, unsigned words)
{
   if (!ssa_is_valid(shader))
      return false;
   for (unsigned i = 0; i < count; ++i) {
      for (unsigned lane = 0; lane < 256; lane += 37) {
         struct machine m = {.id = {lane % 4, lane / 4, 0}};
         memcpy(m.in, inputs[i], sizeof(inputs[i]));
         uint32_t want[WORDS] = {0};
         reference(m.in, m.id, want);
         if (!same(name, stage, shader, &m, want, words))
            return false;
      }
   }
   return true;
}

/* Evaluate every input before and after the pipeline. The shader stays in
 * place: nir_shader_clone() does not link jumps to a continue construct. */
static bool
prove(const char *name, nir_shader *shader, reference_fn reference, const uint32_t (*inputs)[8],
      unsigned count, unsigned words)
{
   bool ok = matches(name, "imported", shader, reference, inputs, count, words);
   if (ok) {
      nir_lower_continue_constructs(shader); /* the last step of spirv_to_nir() */
      ok = matches(name, "continues lowered", shader, reference, inputs, count, words);
   }
   if (ok) {
      finalize(shader);
      if (getenv("PIANO_TEST_PRINT_NIR"))
         nir_print_shader(shader, stdout);
      ok = matches(name, "finalized", shader, reference, inputs, count, words);
   }
   ralloc_free(shader);
   if (ok)
      printf("%s: %u inputs match before and after the ir3 passes\n", name, count);
   return ok;
}

/* Words from 0 to 3, so that every comparison with a loop counter can hit. */
static void
small_words(uint32_t (*in)[8], unsigned count)
{
   uint32_t seed = 1;
   for (unsigned i = 0; i < count; ++i)
      for (unsigned w = 0; w < 8; ++w)
         in[i][w] = (seed = seed * 1664525u + 1013904223u) >> 30;
}

/* ---- d1f184ac6c1 nir/simplify_loops and its three corrections ---------- */

static void
continue_ssa_reference(const uint32_t *in, const uint32_t *id, uint32_t *out)
{
   uint32_t x = 0, y = 0;
   for (uint32_t i = 0; i < 4; ++i) {
      if (in[0] == i)
         break;
      if (in[1] == i)
         continue;
      x += in[2] * 3 + i;
   }
   for (uint32_t i = 0; i < 4; ++i) {
      uint32_t t = in[7];
      if (in[3] != i) {
         if (in[4] == i) {
            if (in[6] == i)
               continue;
            break;
         }
         t = in[5] * 5 + i;
         y += t;
      }
      y += t + 100;
   }
   out[0] = x;
   out[1] = y;
}

static nir_loop *
begin_counted_loop(nir_builder *b, nir_variable *i)
{
   nir_store_var(b, i, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_loop_add_continue_construct(loop);
   b->cursor = nir_before_cf_list(&loop->continue_list);
   nir_store_var(b, i, nir_iadd_imm(b, nir_load_var(b, i), 1), 1);
   b->cursor = nir_before_cf_list(&loop->body);
   nir_break_if(b, nir_uge_imm(b, nir_load_var(b, i), 4));
   return loop;
}

static bool
continue_ssa(void)
{
   /* A value defined beside a nested exit is used after the merge, directly in
    * the first loop, directly and through a phi in the second. Removing the
    * continue opens a path around the definition. */
   nir_builder b = begin("continue-ssa");
   nir_def *in[8];
   for (unsigned w = 0; w < 8; ++w)
      in[w] = input(&b, w);
   nir_variable *x = nir_local_variable_create(b.impl, glsl_uint_type(), "x");
   nir_variable *y = nir_local_variable_create(b.impl, glsl_uint_type(), "y");
   nir_variable *i = nir_local_variable_create(b.impl, glsl_uint_type(), "i");
   nir_store_var(&b, x, nir_imm_int(&b, 0), 1);
   nir_store_var(&b, y, nir_imm_int(&b, 0), 1);

   nir_loop *loop = begin_counted_loop(&b, i);
   {
      nir_def *n = nir_load_var(&b, i);
      nir_if *outer = nir_push_if(&b, nir_ine(&b, in[0], n));
      nir_if *inner = nir_push_if(&b, nir_ieq(&b, in[1], n));
      nir_jump(&b, nir_jump_continue);
      nir_pop_if(&b, inner);
      nir_def *t = nir_iadd(&b, nir_imul_imm(&b, in[2], 3), n);
      nir_push_else(&b, outer);
      nir_jump(&b, nir_jump_break);
      nir_pop_if(&b, outer);
      nir_store_var(&b, x, nir_iadd(&b, nir_load_var(&b, x), t), 1);
   }
   nir_pop_loop(&b, loop);

   loop = begin_counted_loop(&b, i);
   {
      nir_def *n = nir_load_var(&b, i);
      nir_if *outer = nir_push_if(&b, nir_ine(&b, in[3], n));
      nir_if *inner = nir_push_if(&b, nir_ine(&b, in[4], n));
      nir_def *t = nir_iadd(&b, nir_imul_imm(&b, in[5], 5), n);
      nir_push_else(&b, inner);
      nir_if *leave = nir_push_if(&b, nir_ieq(&b, in[6], n));
      nir_jump(&b, nir_jump_continue);
      nir_push_else(&b, leave);
      nir_jump(&b, nir_jump_break);
      nir_pop_if(&b, leave);
      nir_pop_if(&b, inner);
      nir_store_var(&b, y, nir_iadd(&b, nir_load_var(&b, y), t), 1);
      nir_push_else(&b, outer);
      nir_def *other = nir_mov(&b, in[7]);
      nir_pop_if(&b, outer);
      t = nir_if_phi(&b, t, other);
      nir_store_var(&b, y, nir_iadd(&b, nir_load_var(&b, y), nir_iadd_imm(&b, t, 100)), 1);
   }
   nir_pop_loop(&b, loop);
   output(&b, 0, nir_load_var(&b, x));
   output(&b, 1, nir_load_var(&b, y));
   static uint32_t inputs[512][8];
   small_words(inputs, ARRAY_SIZE(inputs));
   return prove("continue-ssa", b.shader, continue_ssa_reference, inputs, ARRAY_SIZE(inputs), 2);
}

/* ---- 327109ecb42 nir/opt_uub: fix imax optimization --------------------- */

static void
uub_imax_reference(const uint32_t *in, const uint32_t *id, uint32_t *out)
{
   out[0] = MAX2((int32_t)(in[0] & 7), 10);
   out[1] = MIN2((int32_t)(in[0] & 7), 10);
}

static bool
uub_imax(void)
{
   nir_builder b = begin("uub-imax");
   nir_def *x = nir_iand_imm(&b, input(&b, 0), 7);
   output(&b, 0, nir_imax(&b, x, nir_imm_int(&b, 10)));
   output(&b, 1, nir_imin(&b, x, nir_imm_int(&b, 10)));
   static const uint32_t in[][8] = {{0}, {3}, {7}, {0xffffffff}};
   return prove("uub-imax", b.shader, uub_imax_reference, in, ARRAY_SIZE(in), 2);
}

/* ---- 2f052e90bfc nir/range_analysis: components of loop phis ------------ */

static void
uub_components_reference(const uint32_t *in, const uint32_t *id, uint32_t *out)
{
   uint32_t v = 0;
   for (uint32_t i = 0; i < (in[0] & 15); ++i)
      v = in[1] == i ? id[0] : in[2] == i ? id[1] : v;
   out[0] = MIN2(v, 5u);
}

static bool
uub_components(void)
{
   /* id.x is below 4 and id.y below 64. Both reach the loop phi through one
    * definition, so a walk that visits a definition once misses id.y. */
   nir_builder b = begin("uub-components");
   nir_def *trips = nir_iand_imm(&b, input(&b, 0), 15);
   nir_def *first = input(&b, 1), *second = input(&b, 2);
   nir_def *id = nir_load_local_invocation_id(&b);
   nir_variable *v = nir_local_variable_create(b.impl, glsl_uint_type(), "v");
   nir_variable *i = nir_local_variable_create(b.impl, glsl_uint_type(), "i");
   nir_store_var(&b, v, nir_imm_int(&b, 0), 1);
   nir_store_var(&b, i, nir_imm_int(&b, 0), 1);
   nir_loop *loop = nir_push_loop(&b);
   {
      nir_def *n = nir_load_var(&b, i);
      nir_break_if(&b, nir_uge(&b, n, trips));
      nir_store_var(&b, v,
                    nir_bcsel(&b, nir_ieq(&b, first, n), nir_channel(&b, id, 0),
                              nir_bcsel(&b, nir_ieq(&b, second, n), nir_channel(&b, id, 1),
                                        nir_load_var(&b, v))), 1);
      nir_store_var(&b, i, nir_iadd_imm(&b, n, 1), 1);
   }
   nir_pop_loop(&b, loop);
   output(&b, 0, nir_umin_imm(&b, nir_load_var(&b, v), 5));
   static const uint32_t in[][8] = {{4, 0, 2}, {4, 2, 0}, {4, 9, 1}, {0, 0, 0}, {15, 3, 12}};
   return prove("uub-components", b.shader, uub_components_reference, in, ARRAY_SIZE(in), 1);
}

/* ---- 1de349c3df9 nir/opt_large_constants: equal bytes, one inlined ------ */

static bool
large_constants(void)
{
   /* The same 64 bytes as an array of uint, which the pass turns into
    * arithmetic, and as an array of structures, which needs constant data. */
   const struct glsl_struct_field field = {.type = glsl_uint_type(), .name = "x", .location = -1};
   const struct glsl_type *type[2] = {
      glsl_array_type(glsl_uint_type(), 4, 0),
      glsl_array_type(glsl_struct_type(&field, 1, "s", false), 4, 0),
   };
   static const uint32_t table[4] = {3, 1, 0, 2};
   bool ok = true;
   for (unsigned order = 0; order < 2; ++order) {
      nir_builder b = begin("large-constants");
      nir_def *index = nir_iand_imm(&b, input(&b, 0), 3);
      nir_deref_instr *derefs[2];
      for (unsigned k = 0; k < 2; ++k) {
         const unsigned t = k ^ order;
         derefs[t] = nir_build_deref_var(&b, nir_local_variable_create(b.impl, type[t], "table"));
         for (unsigned i = 0; i < 4; ++i) {
            nir_deref_instr *e = nir_build_deref_array_imm(&b, derefs[t], i);
            nir_store_deref(&b, t ? nir_build_deref_struct(&b, e, 0) : e, nir_imm_int(&b, table[i]), 1);
         }
      }
      output(&b, 0, nir_load_deref(&b, nir_build_deref_array(&b, derefs[0], index)));
      output(&b, 1, nir_load_deref(&b, nir_build_deref_struct(&b, nir_build_deref_array(&b, derefs[1], index), 0)));
      /* As in ir3_nir_lower_variant(). */
      CHECK(nir_opt_large_constants(b.shader, glsl_get_vec4_size_align_bytes, 32));
      for (unsigned i = 0; i < 4 && ok; ++i) {
         const struct machine m = {.in = {i}};
         const uint32_t want[2] = {table[i], table[i]};
         ok = same("large-constants", "lowered", b.shader, &m, want, 2);
      }
      ralloc_free(b.shader);
   }
   if (ok)
      printf("large-constants: both tables read back\n");
   return ok;
}

/* ---- 2755d64a645 ir3: relative constant base offsets -------------------- */

static bool
const_offset(void)
{
   bool ok = true;
   for (unsigned base = 500; base < 1040 && ok; ++base) {
      nir_builder b = begin("const-offset");
      nir_def *offset = input(&b, 0);
      nir_def *v = nir_load_const_ir3(&b, 4, 32, offset, .base = base);
      output(&b, 0, v);
      ir3_nir_fixup_load_const_ir3(b.shader);
      unsigned covered = 0;
      nir_foreach_block(blk, b.impl) {
         nir_foreach_instr(instr, blk) {
            if (instr->type != nir_instr_type_intrinsic ||
                nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_const_ir3)
               continue;
            nir_intrinsic_instr *load = nir_instr_as_intrinsic(instr);
            const unsigned first = nir_intrinsic_base(load);
            covered += load->def.num_components;
            /* c<a0.x + N> is a signed 10-bit field: 511 is the last offset. */
            if (first + load->def.num_components > 512) {
               fprintf(stderr, "const-offset: base %u leaves c<a0.x + %u>\n", base,
                       first + load->def.num_components - 1);
               ok = false;
            }
         }
      }
      CHECK(covered == 4);
      ralloc_free(b.shader);
   }
   if (ok)
      printf("const-offset: every component offset fits\n");
   return ok;
}

/* ---- ir3 programs ------------------------------------------------------- */

static char *
assemble(nir_shader *nir, struct ir3_shader_variant **variant)
{
   const struct ir3_shader_options options = {
      .api_wavesize = IR3_SINGLE_ONLY, .real_wavesize = IR3_SINGLE_ONLY,
   };
   const struct ir3_shader_key key = {0};
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   ir3_finalize_nir(compiler, &options.nir_options, nir);
   struct ir3_shader *shader = ir3_shader_from_nir(compiler, nir, &options);
   struct ir3_shader_variant *v = ir3_shader_create_variant(shader, &key, false);
   CHECK(v && v->bin);
   char *text = NULL;
   size_t bytes = 0;
   FILE *stream = open_memstream(&text, &bytes);
   const struct isa_decode_options decode = {.gpu_id = 800, .show_errors = true, .branch_labels = true};
   ir3_isa_disasm(v->bin, v->info.sizedwords * 4, stream, &decode);
   fclose(stream);
   if (getenv("PIANO_TEST_PRINT_DISASSEMBLY"))
      puts(text);
   *variant = v;
   return text;
}

static bool
has_line(const char *text, const char *first, const char *second)
{
   for (const char *line = text, *end; *line; line = *end ? end + 1 : end) {
      end = line + strcspn(line, "\n");
      const char *a = strstr(line, first);
      const char *b = a ? strstr(a, second) : NULL;
      if (b && b < end)
         return true;
   }
   return false;
}

/* 5a9db0be64e: (sat) on an integer instruction saturates the integer. */
static bool
integer_saturate(void)
{
   nir_builder b = begin("integer-saturate");
   output(&b, 0, nir_fsat(&b, nir_iadd(&b, input(&b, 0), input(&b, 1))));
   output(&b, 1, nir_fsat(&b, nir_ixor(&b, input(&b, 2), input(&b, 3))));
   output(&b, 2, nir_fsat(&b, nir_fadd(&b, input(&b, 4), input(&b, 5))));
   struct ir3_shader_variant *v;
   char *text = assemble(b.shader, &v);
   CHECK(has_line(text, "add.f", "(sat)")); /* the fold itself still works */
   const bool ok = !has_line(text, "add.u", "(sat)") && !has_line(text, "add.s", "(sat)") &&
                   !has_line(text, "xor.b", "(sat)");
   puts(ok ? "integer-saturate: (sat) only on float instructions"
           : "integer-saturate: (sat) folded into an integer instruction");
   free(text);
   return ok;
}

/* 8511f446715: alias.rt has no relative constant source. A one-component color is
 * the shape in which the mov itself feeds the output. */
static bool
relative_output(void)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  ir3_get_compiler_options(compiler), "relative-output");
   b.shader->info.num_ubos = 2;
   b.shader->num_outputs = 1;
   nir_def *index = nir_iand_imm(&b, nir_f2u32(&b, nir_channel(&b, nir_load_frag_coord(&b), 0)), 7);
   nir_def *color = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, 1), nir_imul_imm(&b, index, 16),
                                 .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER, .align_mul = 16,
                                 .range_base = 0, .range = 128);
   nir_store_output(&b, color, nir_imm_int(&b, 0), .base = 0, .write_mask = 1,
                    .src_type = nir_type_float32,
                    .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
   struct ir3_shader_variant *v;
   char *text = assemble(b.shader, &v);
   const bool ok = has_line(text, "mov", "c<a0.x") && !has_line(text, "alias", ".rt") &&
                   !v->outputs[0].aliased_components;
   puts(ok ? "relative-output: relative constants reach the color through registers"
           : "relative-output: a relative constant became an alias.rt of c0");
   free(text);
   return ok;
}

/* 9b0a38cabb8: an inactive source lane leaves the destination unchanged. */
static bool
bool_shuffle(void)
{
   bool ok = true;
   for (unsigned op = 0; op < 2; ++op) {
      nir_builder b = begin("bool-shuffle");
      nir_def *lane = nir_load_subgroup_invocation(&b);
      nir_def *value = nir_ine(&b, input(&b, 0), lane);
      nir_def *read = op ? nir_read_invocation(&b, value, nir_iand_imm(&b, input(&b, 1), 63))
                         : nir_shuffle_up(&b, value, nir_imm_int(&b, 1));
      nir_def *guard = nir_ieq_imm(&b, nir_iadd(&b, lane, input(&b, 2)), 0);
      output(&b, 0, nir_b2i32(&b, nir_ior(&b, guard, read)));
      struct ir3_shader_variant *v;
      char *text = assemble(b.shader, &v);
      const char *at = strstr(text, op ? "movs." : "shfl.");
      CHECK(at);
      /* The first use of the result must mask it to 0 or 1. */
      const bool masked = has_line(at, "and.b", "h(1)") || has_line(at, "and.b", ", 1");
      if (!masked)
         fprintf(stderr, "bool-shuffle: the %s result is used unmasked\n", op ? "movs" : "shfl");
      ok &= masked;
      free(text);
   }
   if (ok)
      printf("bool-shuffle: lane reads of booleans are masked to 0 or 1\n");
   return ok;
}

/* ---- SPIR-V ------------------------------------------------------------- */

static nir_shader *
import(const char *path)
{
   FILE *file = fopen(path, "rb");
   CHECK(file);
   static uint32_t words[1 << 16];
   const size_t count = fread(words, 4, ARRAY_SIZE(words), file);
   fclose(file);
   const struct spirv_to_nir_options options = {
      .environment = NIR_SPIRV_VULKAN,
      .ssbo_addr_format = nir_address_format_vec2_index_32bit_offset,
      .ubo_addr_format = nir_address_format_vec2_index_32bit_offset,
      .phys_ssbo_addr_format = nir_address_format_64bit_global,
      .push_const_addr_format = nir_address_format_32bit_offset,
      .shared_addr_format = nir_address_format_32bit_offset,
      .min_ssbo_alignment = 4,
   };
   nir_shader *nir = spirv_to_nir(words, count, NULL, MESA_SHADER_COMPUTE, "main", &options,
                                  ir3_get_compiler_options(compiler));
   CHECK(nir);
   return nir;
}

static nir_shader *
import_compute(const char *path)
{
   nir_shader *nir = import(path);
   nir_lower_variable_initializers(nir, nir_var_function_temp);
   nir_lower_returns(nir);
   nir_inline_functions(nir);
   nir_remove_non_entrypoints(nir);
   nir_lower_variable_initializers(nir, nir_var_all);
   nir_lower_global_vars_to_local(nir);
   nir_split_var_copies(nir);
   nir_lower_var_copies(nir);
   nir_lower_explicit_io(nir, nir_var_mem_ssbo, nir_address_format_vec2_index_32bit_offset);
   return nir;
}

static bool
prove_spirv(const char *name, const char *path, reference_fn reference)
{
   static uint32_t inputs[512][8];
   small_words(inputs, ARRAY_SIZE(inputs));
   return prove(name, import_compute(path), reference, inputs, ARRAY_SIZE(inputs), 2);
}

/* c53e5fee410: ir3-early-merge.spvasm */
static void
early_merge_reference(const uint32_t *in, const uint32_t *id, uint32_t *out)
{
   uint32_t x = 1;
   if (in[0] & 1) {
      if (in[1] & 1)
         goto merge;
   } else {
      x += 2;
   }
   x += 10; /* the early merge block, skipped by the branch above */
merge:
   out[0] = x;
   out[1] = 0;
}

/* ---- mesa-build.patch, nir_loop_analyze: a texel's centre is free ------- */

/* Whether a loop of two trips unrolls that reads at a whole number and adds
 * `filler` more instructions; with an offset it reads at x + offset, or adds
 * the offset to the last of these instructions instead. */
static bool
unrolls(unsigned filler, bool is_signed, float offset, bool last)
{
   nir_builder b = begin("texel-centre");
   nir_def *at = input(&b, 0);
   nir_def *step = input(&b, 1);
   nir_variable *i = nir_local_variable_create(b.impl, glsl_uint_type(), "i");
   nir_variable *sum = nir_local_variable_create(b.impl, glsl_float_type(), "sum");
   nir_store_var(&b, i, nir_imm_int(&b, 0), 1);
   nir_store_var(&b, sum, nir_imm_float(&b, 0), 1);
   nir_loop *loop = nir_push_loop(&b);
   {
      nir_def *n = nir_load_var(&b, i);
      nir_break_if(&b, nir_uge_imm(&b, n, 2));
      nir_def *x = nir_iadd(&b, at, n);
      x = is_signed ? nir_i2f32(&b, x) : nir_u2f32(&b, x);
      if (offset && !last)
         x = nir_fadd_imm(&b, x, offset);
      for (unsigned k = 0; k < filler; ++k)
         x = nir_fmax(&b, x, step);
      if (offset && last)
         x = nir_fadd_imm(&b, x, offset);
      nir_store_var(&b, sum, nir_fadd(&b, nir_load_var(&b, sum), x), 1);
      nir_store_var(&b, i, nir_iadd_imm(&b, n, 1), 1);
   }
   nir_pop_loop(&b, loop);
   output(&b, 0, nir_load_var(&b, sum));
   nir_lower_vars_to_ssa(b.shader);
   nir_opt_copy_prop(b.shader);
   nir_opt_loop_unroll(b.shader);
   bool looped = false;
   foreach_list_typed(nir_cf_node, node, node, &nir_shader_get_entrypoint(b.shader)->body)
      looped |= node->type == nir_cf_node_loop;
   ralloc_free(b.shader);
   return !looped;
}

static bool
texel_centre(void)
{
   /* The largest loop that still unrolls does so with the centre added, and
    * with nothing else added. */
   unsigned filler = 0;
   while (filler < 2048 && unrolls(filler + 1, false, 0, false))
      ++filler;
   CHECK(filler && filler < 2048);
   static const struct {
      bool is_signed;
      float offset;
      bool last, want;
   } reads[] = {{false, 0.5f, false, true}, {true, 0.5f, false, true}, {false, 0.25f, false, false},
                {true, -0.5f, false, false}, {false, 0.5f, true, false}};
   bool ok = true;
   for (unsigned i = 0; i < ARRAY_SIZE(reads); ++i) {
      if (unrolls(filler, reads[i].is_signed, reads[i].offset, reads[i].last) != reads[i].want) {
         fprintf(stderr, "texel-centre: at the limit (%u instructions) %s + %g %s\n", filler,
                 reads[i].last ? "another number" : reads[i].is_signed ? "i2f32(x)" : "u2f32(x)", reads[i].offset,
                 reads[i].want ? "keeps the loop" : "unrolls the loop");
         ok = false;
      }
   }
   if (ok)
      printf("texel-centre: a texel's centre does not count towards the unroll limit\n");
   return ok;
}

/* 9232a22c366: ir3-nested-continue.comp */
static void
nested_continue_reference(const uint32_t *in, const uint32_t *id, uint32_t *out)
{
   uint32_t x = 0, y = 0;
   for (uint32_t i = 0; i < 4; ++i) {
      switch (in[i]) {
      case 0:
         if (in[4] == i)
            break;
         switch (in[5]) {
         case 0:
            if (in[6] == i)
               break;
            if (in[7] == i)
               goto next;
            x += 1;
            break;
         default:
            x += 2;
         }
         x += 100;
         break;
      default:
         x += 1000;
      }
      x += 10000;
   next:
      y += x;
   }
   out[0] = x;
   out[1] = y;
}

/* 60e008560fc: visibility precedes the coherent read, availability follows the write. */
static bool
image_coherence(const char *path)
{
   nir_shader *nir = import(path);
   unsigned reads = 0, writes = 0;
   bool ok = true;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(blk, impl) {
         nir_foreach_instr(instr, blk) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            const bool read = intr->intrinsic == nir_intrinsic_image_deref_load;
            if (!read && intr->intrinsic != nir_intrinsic_image_deref_store)
               continue;
            const nir_memory_semantics want = read ? NIR_MEMORY_MAKE_VISIBLE : NIR_MEMORY_MAKE_AVAILABLE;
            reads += read;
            writes += !read;
            nir_intrinsic_instr *barrier = NULL;
            for (nir_instr *i = read ? nir_instr_prev(instr) : nir_instr_next(instr); i;
                 i = read ? nir_instr_prev(i) : nir_instr_next(i)) {
               if (i->type != nir_instr_type_intrinsic)
                  continue;
               nir_intrinsic_instr *other = nir_instr_as_intrinsic(i);
               if (other->intrinsic == nir_intrinsic_barrier)
                  barrier = other;
               if (other->intrinsic == nir_intrinsic_barrier ||
                   other->intrinsic == nir_intrinsic_image_deref_load ||
                   other->intrinsic == nir_intrinsic_image_deref_store)
                  break;
            }
            if (!barrier || !(nir_intrinsic_memory_semantics(barrier) & want) ||
                !(nir_intrinsic_memory_modes(barrier) & nir_var_image)) {
               fprintf(stderr, "image-coherence: no %s barrier %s the image %s\n",
                       read ? "visibility" : "availability", read ? "before" : "after",
                       read ? "read" : "write");
               ok = false;
            }
         }
      }
   }
   CHECK(reads == 1 && writes == 1);
   if (ok)
      printf("image-coherence: barriers are on the right side of the accesses\n");
   ralloc_free(nir);
   return ok;
}

int
main(int argc, char **argv)
{
   static const struct {
      const char *name;
      bool (*run)(void);
      reference_fn reference;
   } cases[] = {
      {"continue-ssa", continue_ssa},
      {"uub-imax", uub_imax},
      {"uub-components", uub_components},
      {"large-constants", large_constants},
      {"const-offset", const_offset},
      {"integer-saturate", integer_saturate},
      {"relative-output", relative_output},
      {"bool-shuffle", bool_shuffle},
      {"texel-centre", texel_centre},
      {"early-merge", NULL, early_merge_reference},
      {"nested-continue", NULL, nested_continue_reference},
      {"image-coherence"},
   };
   CHECK(argc >= 2);
   glsl_type_singleton_init_or_ref();
   const struct fd_dev_id id = {.chip_id = PIANO_GPU_CHIP_ID};
   dev_info = fd_dev_info(&id);
   const struct ir3_compiler_options options = {
      .push_ubo_with_preamble = dev_info.props.load_shader_consts_via_preamble,
      .disable_cache = true,
      .bindless_fb_read_descriptor = -1,
      .bindless_fb_read_slot = -1,
      .storage_16bit = dev_info.props.storage_16bit,
      .storage_8bit = dev_info.props.storage_8bit,
   };
   compiler = ir3_compiler_create(NULL, &id, &dev_info, &options);
   CHECK(compiler);
   int status = 2;
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      if (strcmp(argv[1], cases[i].name))
         continue;
      CHECK(argc == (cases[i].run ? 2 : 3));
      status = !(cases[i].run ? cases[i].run() :
                 cases[i].reference ? prove_spirv(cases[i].name, argv[2], cases[i].reference) :
                 image_coherence(argv[2]));
   }
   if (status == 2)
      fprintf(stderr, "unknown case %s\n", argv[1]);
   ir3_compiler_destroy(compiler);
   glsl_type_singleton_decref();
   return status;
}
