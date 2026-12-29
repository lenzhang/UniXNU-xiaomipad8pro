/* SPDX-License-Identifier: MIT */
/* Software model of one Direct compute dispatch.
 *
 * Runs the NIR that ir3 receives (model_capture, called in place of
 * ir3_shader_from_nir) for whole threadgroups in lockstep: buffers through the
 * storage table, bindless buffer views, threadgroup memory, subgroup shuffles,
 * nearest-sampled 2D and 2D array textures, and image stores. ALU operations
 * are evaluated by nir_eval_const_opcode.
 *
 * Two rules come from the device, not from NIR. A nearest sample reads texel
 * floor(u * size), the product rounded to a 32-bit float, and the device's
 * reciprocal of 2016 is one ulp below the correctly rounded one, so also those
 * of 1008 and 504, which have its mantissa. Both were read off one PianoA830
 * result, a 2016 x 1512 image sampled at x / size, y / size for whole x and y
 * (W-223): they give the texel the device read in all of its 2015 columns and
 * 1511 rows; an exact product or a correctly rounded reciprocal of 2016 does
 * not. They then reproduced the results of six other dumped layers (504, 1008,
 * 127 and 76 wide). The rule is TPL1_MODE_CNTL's COORD_TRUNCATE: rounding to
 * the nearest coordinate step would have moved none of the 1496 columns that
 * moved.
 * Mesa allows the reciprocal an ulp either way, so a test sets `ulps` to have
 * every reciprocal that much off; what it checks must not depend on it. */
#ifndef PIANO_COMPUTE_MODEL_H
#define PIANO_COMPUTE_MODEL_H
#include "compiler.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_constant_expressions.h"
#include "util/half_float.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MODEL_CHECK(test) do { if (!(test)) { fprintf(stderr, "compute model %d: %s\n", __LINE__, #test); abort(); } } while (0)

#ifndef MODEL_GROUP
#define MODEL_GROUP 256 /* the most threads of a group; Metal allows 1024 */
#endif
enum { MODEL_THREADS = MODEL_GROUP, MODEL_VARS = 128, MODEL_ELEMENTS = 1024, MODEL_RANGES = 64, MODEL_HEAP = 16, MODEL_SHARED = 32768 };
enum { MODEL_BUFFER_VIEW = 0x10000 };

struct model_value { nir_const_value c[4]; };

struct model_texture {
   unsigned width, height, layers;
   bool array;
   float *texel; /* RGBA, x then y then layer */
   uint32_t sampler; /* the constexpr sampler's state, compiler.h */
};

struct model_range { uint64_t address; uint32_t bytes; uint8_t *data; };

struct model {
   nir_shader *nir;
   nir_function_impl *impl;
   unsigned threads, subgroup, group[3];
   uint32_t groups[3];                               /* the grid, for a shader that asks */
   struct model_value *ssa[MODEL_THREADS];
   struct model_value var[MODEL_THREADS][MODEL_ELEMENTS]; /* function variables, an array's elements in a row */
   const nir_variable *vars[MODEL_VARS];
   unsigned var_at[MODEL_VARS], var_count, elements;
   const nir_block *prev[MODEL_THREADS];
   bool broken[MODEL_THREADS], continued[MODEL_THREADS];
   uint8_t shared[MODEL_SHARED];
   struct { uint16_t writer, reader, written, read; } touched[MODEL_SHARED]; /* a thread plus one, and at which `step` */
   uint16_t step;                                    /* counts the barriers of one wave */
   uint64_t races;                                   /* accesses to threadgroup memory no barrier orders */
   uint32_t storage[PIANO_DIRECT_BINDINGS * 4];      /* PIANO_DIRECT_AIR_STORAGE_UBO */
   uint32_t air[PIANO_DIRECT_AIR_DATA_DWORDS];       /* PIANO_DIRECT_AIR_UBO */
   uint64_t root[PIANO_ROOT_FIRST_SLOT + 2 * PIANO_DIRECT_BINDINGS][4]; /* PIANO_DIRECT_AIR_ROOT_UBO, pm4.cpp pack_roots */
   uint64_t arguments[2];                            /* PIANO_DIRECT_ARGUMENT_UBO: where the root table is */
   uint8_t sink[256];                                /* where an access past a buffer's end goes */
   struct model_range range[MODEL_RANGES];
   unsigned ranges;
   uint8_t view[PIANO_DIRECT_BINDINGS];              /* bindless buffer view -> slot */
   struct model_texture *heap[MODEL_HEAP];           /* texture, and its sampler one above */
   int ulps;                                         /* added to every inexact reciprocal; 0: as measured */
   uint64_t instructions, samples, stores, atomics;
};

static uint64_t
model_map(struct model *m, void *data, uint32_t bytes)
{
   MODEL_CHECK(m->ranges < MODEL_RANGES);
   const uint64_t address = 0x100000000ull * (m->ranges + 1);
   m->range[m->ranges++] = (struct model_range){address, bytes, data};
   return address;
}

static void
model_buffer(struct model *m, unsigned slot, void *data, uint32_t bytes)
{
   const uint64_t address = model_map(m, data, bytes);
   m->storage[4 * slot] = (uint32_t)address;
   m->storage[4 * slot + 1] = address >> 32;
   m->storage[4 * slot + 2] = bytes;
   uint64_t *const root = m->root[PIANO_ROOT_FIRST_SLOT + slot];
   root[0] = root[1] = address, root[2] = bytes;
   /* The rows a pointer from memory is looked up in, by address. */
   m->root[1][1] = PIANO_ROOT_FIRST_SLOT + PIANO_DIRECT_BINDINGS;
   memcpy(m->root[m->root[1][1] + m->root[1][2]++], root, sizeof(m->root[0]));
}

/* The bytes at `address`; a shader never leaves a buffer, whatever it asks. */
static uint8_t *
model_bytes(struct model *m, uint64_t address, uint32_t bytes)
{
   for (unsigned i = 0; i < m->ranges; ++i) {
      const struct model_range *r = &m->range[i];
      if (address >= r->address && address - r->address + bytes <= r->bytes)
         return r->data + (address - r->address);
   }
   fprintf(stderr, "compute model: access of %u bytes at %#llx is outside every buffer\n", bytes,
           (unsigned long long)address);
   abort();
}

static nir_const_value
model_read(const uint8_t *p, unsigned bits)
{
   nir_const_value v;
   memset(&v, 0, sizeof(v));
   memcpy(&v, p, bits / 8);
   return v;
}

/* The texel a nearest sample reads on one axis, or -1 outside an axis that reads
 * zero there: clamp to zero (4), or to a transparent black border (5), how a
 * constexpr sampler states the same. `u` is the coordinate the shader hands to
 * the sampler, `shift` where its word has the axis. */
static int
model_nearest(float u, unsigned size, int offset, uint32_t sampler, unsigned shift)
{
   const unsigned address = (sampler >> shift) & 7, border = (sampler >> 14) & 3;
   const double texel = floorf(u * (float)size) + offset;
   MODEL_CHECK(address == 0 || address == 4 || (address == 5 && border == 0));
   if (address && !(texel >= 0 && texel < size))
      return -1;
   return texel < 0 ? 0 : texel > size - 1 ? (int)size - 1 : (int)texel;
}

static const struct model_value *
model_src(struct model *m, unsigned t, nir_src src)
{
   return &m->ssa[t][src.ssa->index];
}

static void
model_tex(struct model *m, unsigned t, const nir_tex_instr *tex, struct model_value *out)
{
   uint32_t handle = 0;
   const struct model_value *coord = NULL, *offset = NULL;
   for (unsigned i = 0; i < tex->num_srcs; ++i) {
      const struct model_value *v = model_src(m, t, tex->src[i].src);
      switch (tex->src[i].src_type) {
      case nir_tex_src_texture_handle: handle = v->c[0].u32; break;
      case nir_tex_src_sampler_handle: MODEL_CHECK(v->c[0].u32); break;
      case nir_tex_src_coord: coord = v; break;
      case nir_tex_src_offset: offset = v; break;
      case nir_tex_src_lod: MODEL_CHECK(v->c[0].u32 == 0); break;
      default: MODEL_CHECK(!"texture source");
      }
   }
   MODEL_CHECK(handle < MODEL_HEAP && m->heap[handle]);
   const struct model_texture *image = m->heap[handle];
   MODEL_CHECK(tex->sampler_dim == GLSL_SAMPLER_DIM_2D);
   if (tex->op == nir_texop_txs) {
      out->c[0].u32 = image->width, out->c[1].u32 = image->height;
      if (tex->is_array)
         out->c[2].u32 = image->layers;
      return;
   }
   int x, y, layer = 0; /* ir3 has already added the half that rounds a layer */
   if (tex->op == nir_texop_txf) {
      x = coord->c[0].i32, y = coord->c[1].i32;
      if (tex->is_array)
         layer = coord->c[2].i32;
      if (x < 0 || y < 0 || x >= (int)image->width || y >= (int)image->height || layer < 0 || layer >= (int)image->layers)
         x = -1;
   } else {
      MODEL_CHECK(tex->op == nir_texop_txl && !(image->sampler & 6)); /* nearest */
      x = model_nearest(coord->c[0].f32, image->width, offset ? offset->c[0].i32 : 0, image->sampler, 5);
      y = model_nearest(coord->c[1].f32, image->height, offset ? offset->c[1].i32 : 0, image->sampler, 8);
      if (tex->is_array)
         layer = CLAMP((int)floorf(coord->c[2].f32), 0, (int)image->layers - 1);
   }
   m->samples++;
   for (unsigned i = 0; i < tex->def.num_components; ++i) {
      const float value = x < 0 || y < 0 ? 0.0f :
         image->texel[4 * (((size_t)layer * image->height + y) * image->width + x) + i];
      if (nir_alu_type_get_base_type(tex->dest_type) != nir_type_float) {
         MODEL_CHECK(tex->def.bit_size == 32);
         out->c[i].i32 = (int32_t)value;
      } else if (tex->def.bit_size == 16)
         out->c[i].u16 = _mesa_float_to_half(value);
      else
         out->c[i].f32 = value;
   }
}

/* The storage of a function variable, or of one element of an array or of arrays of them;
 * NULL for an element outside the array, which holds no value. */
static struct model_value *
model_var(struct model *m, unsigned t, nir_src src)
{
   const nir_deref_instr *d = nir_src_as_deref(src);
   uint32_t element = 0, length = 1;
   bool inside = true;
   MODEL_CHECK(d);
   while (d->deref_type == nir_deref_type_array) {
      const uint32_t index = model_src(m, t, d->arr.index)->c[0].u32;
      d = nir_deref_instr_parent(d);
      inside &= index < glsl_get_length(d->type);
      element += index * length;
      length *= glsl_get_length(d->type);
   }
   MODEL_CHECK(d->deref_type == nir_deref_type_var);
   unsigned i = 0;
   while (i < m->var_count && m->vars[i] != d->var)
      ++i;
   if (i == m->var_count) {
      MODEL_CHECK(i < MODEL_VARS && m->elements + length <= MODEL_ELEMENTS);
      m->vars[i] = d->var;
      m->var_at[i] = m->elements;
      m->elements += length;
      m->var_count++;
   }
   return inside ? &m->var[t][m->var_at[i] + element] : NULL;
}

/* The bytes a global access adds to its base address. */
static uint64_t
model_offset(const nir_intrinsic_instr *in, const struct model_value *offset)
{
   return ((uint64_t)offset->c[0].u32 << nir_intrinsic_offset_shift(in)) + (int64_t)nir_intrinsic_base(in);
}

/* The model runs its threads in step, so a barrier that is missing changes no answer: count the bytes of
 * threadgroup memory two threads touch, one of them writing, with no barrier between that orders the two. */
static void
model_touch(struct model *m, unsigned t, uint32_t at, unsigned bytes, bool write)
{
   for (uint32_t i = at; i < at + bytes; ++i) {
      const unsigned me = t + 1, w = m->touched[i].writer, r = m->touched[i].reader;
      /* Another wave's access meets this one whatever this wave's barriers; one of many readers may be in any. */
      const bool wrote = w && w != me && ((w - 1) / m->subgroup != t / m->subgroup || m->touched[i].written == m->step);
      const bool read = r && r != me && (r == UINT16_MAX || (r - 1) / m->subgroup != t / m->subgroup ||
                                         m->touched[i].read == m->step);
      m->races += wrote || (write && read);
      if (write)
         m->touched[i].writer = me, m->touched[i].written = m->step;
      else
         m->touched[i].reader = r && r != me ? UINT16_MAX : me, m->touched[i].read = m->step;
   }
}

static void
model_intrinsic(struct model *m, unsigned t, const nir_intrinsic_instr *in, const bool *live,
                struct model_value *out)
{
   const unsigned bits = nir_intrinsic_infos[in->intrinsic].has_dest ? in->def.bit_size : 0;
   const unsigned n = nir_intrinsic_infos[in->intrinsic].has_dest ? in->def.num_components : 0;
   const unsigned srcs = nir_intrinsic_infos[in->intrinsic].num_srcs;
   const struct model_value *a = srcs > 0 ? model_src(m, t, in->src[0]) : NULL;
   const struct model_value *b = srcs > 1 ? model_src(m, t, in->src[1]) : NULL;
   switch (in->intrinsic) {
   case nir_intrinsic_load_workgroup_id:
      for (unsigned i = 0; i < 3; ++i)
         out->c[i].u32 = m->group[i];
      return;
   case nir_intrinsic_load_num_workgroups:
      for (unsigned i = 0; i < 3; ++i)
         out->c[i].u32 = m->groups[i];
      return;
   case nir_intrinsic_load_base_workgroup_id:
      return;
   case nir_intrinsic_load_local_invocation_index:
      out->c[0].u32 = t;
      return;
   case nir_intrinsic_load_local_invocation_id: {
      const uint16_t *local = m->nir->info.workgroup_size;
      out->c[0].u32 = t % local[0];
      out->c[1].u32 = t / local[0] % local[1];
      out->c[2].u32 = t / local[0] / local[1];
      return;
   }
   case nir_intrinsic_load_subgroup_id: out->c[0].u32 = t / m->subgroup; return;
   case nir_intrinsic_load_subgroup_invocation: out->c[0].u32 = t % m->subgroup; return;
   case nir_intrinsic_load_subgroup_size: out->c[0].u32 = m->subgroup; return;
   case nir_intrinsic_shuffle_xor: {
      const unsigned lane = t % m->subgroup ^ b->c[0].u32;
      MODEL_CHECK(lane < m->subgroup);
      const unsigned from = t - t % m->subgroup + lane;
      /* A lane that is not running holds no value; the compiler selects it away. */
      if (from < m->threads && live[from])
         *out = *model_src(m, from, in->src[0]);
      return;
   }
   case nir_intrinsic_shuffle: {
      const unsigned from = t - t % m->subgroup + b->c[0].u32;
      if (b->c[0].u32 < m->subgroup && from < m->threads && live[from])
         *out = *model_src(m, from, in->src[0]);
      return;
   }
   case nir_intrinsic_reduce: {
      const unsigned cluster = nir_intrinsic_cluster_size(in) ? nir_intrinsic_cluster_size(in) : m->subgroup;
      bool any = false;
      for (unsigned i = t - t % cluster; i < m->threads && i / cluster == t / cluster; ++i) {
         if (!live[i])
            continue;
         nir_const_value next = model_src(m, i, in->src[0])->c[0], *srcs[] = {&out->c[0], &next};
         if (any)
            nir_eval_const_opcode(nir_intrinsic_reduction_op(in), &out->c[0], NULL, 1, bits, srcs,
                                  m->nir->info.float_controls_execution_mode);
         else
            out->c[0] = next;
         any = true;
      }
      return;
   }
   case nir_intrinsic_vote_any:
   case nir_intrinsic_vote_all: {
      const bool any = in->intrinsic == nir_intrinsic_vote_any;
      out->c[0].b = !any;
      for (unsigned i = t - t % m->subgroup; i < m->threads && i / m->subgroup == t / m->subgroup; ++i)
         if (live[i] && model_src(m, i, in->src[0])->c[0].b == any)
            out->c[0].b = any;
      return;
   }
   case nir_intrinsic_bindless_resource_ir3:
      out->c[0].u32 = a->c[0].u32 | (nir_intrinsic_desc_set(in) == PIANO_DIRECT_STORAGE_SET ? MODEL_BUFFER_VIEW : 0);
      return;
   case nir_intrinsic_load_ubo: {
      const void *words = NULL;
      uint32_t limit = 0;
      switch (a->c[0].u32) {
      case PIANO_DIRECT_ARGUMENT_UBO: words = m->arguments, limit = sizeof(m->arguments); break;
      case PIANO_DIRECT_AIR_UBO: words = m->air, limit = sizeof(m->air); break;
      case PIANO_DIRECT_AIR_STORAGE_UBO: words = m->storage, limit = sizeof(m->storage); break;
      case PIANO_DIRECT_AIR_ROOT_UBO: words = m->root, limit = sizeof(m->root); break;
      }
      MODEL_CHECK(words && b->c[0].u32 + n * bits / 8 <= limit);
      for (unsigned i = 0; i < n; ++i)
         out->c[i] = model_read((const uint8_t *)words + b->c[0].u32 + i * bits / 8, bits);
      return;
   }
   case nir_intrinsic_load_global:
   case nir_intrinsic_load_global_constant:
   case nir_intrinsic_load_global_offset: {
      const uint64_t at = in->intrinsic == nir_intrinsic_load_global_offset ? model_offset(in, b) : 0;
      const uint8_t *p = model_bytes(m, a->c[0].u64 + at, n * bits / 8);
      for (unsigned i = 0; i < n; ++i)
         out->c[i] = model_read(p + i * bits / 8, bits);
      return;
   }
   case nir_intrinsic_store_global:
   case nir_intrinsic_store_global_offset: {
      const uint64_t at = srcs > 2 ? model_offset(in, model_src(m, t, in->src[2])) : 0;
      uint8_t *p = model_bytes(m, b->c[0].u64 + at, in->src[0].ssa->num_components * in->src[0].ssa->bit_size / 8);
      u_foreach_bit(i, nir_intrinsic_write_mask(in))
         memcpy(p + i * in->src[0].ssa->bit_size / 8, &a->c[i], in->src[0].ssa->bit_size / 8);
      m->stores++;
      return;
   }
   case nir_intrinsic_global_atomic:
   case nir_intrinsic_global_atomic_swap:
   case nir_intrinsic_shared_atomic:
   case nir_intrinsic_shared_atomic_swap: {
      const bool shared = in->intrinsic == nir_intrinsic_shared_atomic || in->intrinsic == nir_intrinsic_shared_atomic_swap;
      const uint32_t at = shared ? a->c[0].u32 + nir_intrinsic_base(in) : 0;
      MODEL_CHECK(bits == 32 && at + 4 <= MODEL_SHARED);
      uint8_t *p = shared ? m->shared + at : model_bytes(m, a->c[0].u64, 4);
      const nir_const_value old = model_read(p, 32);
      nir_const_value next = b->c[0];
      switch (nir_intrinsic_atomic_op(in)) {
      case nir_atomic_op_iadd: next.u32 = old.u32 + next.u32; break;
      case nir_atomic_op_imin: next.i32 = MIN2(old.i32, next.i32); break;
      case nir_atomic_op_umin: next.u32 = MIN2(old.u32, next.u32); break;
      case nir_atomic_op_imax: next.i32 = MAX2(old.i32, next.i32); break;
      case nir_atomic_op_umax: next.u32 = MAX2(old.u32, next.u32); break;
      case nir_atomic_op_iand: next.u32 &= old.u32; break;
      case nir_atomic_op_ior: next.u32 |= old.u32; break;
      case nir_atomic_op_ixor: next.u32 ^= old.u32; break;
      case nir_atomic_op_xchg: break;
      case nir_atomic_op_cmpxchg: next = old.u32 == next.u32 ? model_src(m, t, in->src[2])->c[0] : old; break;
      default: MODEL_CHECK(!"atomic operation");
      }
      memcpy(p, &next, 4);
      out->c[0] = old;
      m->stores++;
      m->atomics += shared;
      return;
   }
   case nir_intrinsic_load_ssbo: {
      MODEL_CHECK(a->c[0].u32 >= MODEL_BUFFER_VIEW && a->c[0].u32 - MODEL_BUFFER_VIEW < PIANO_DIRECT_BINDINGS);
      const uint32_t *slot = &m->storage[4 * m->view[a->c[0].u32 - MODEL_BUFFER_VIEW]];
      const uint64_t base = slot[0] | (uint64_t)slot[1] << 32;
      const uint64_t at = (uint64_t)b->c[0].u32 << nir_intrinsic_offset_shift(in);
      /* A buffer view returns zero for an element past its end. */
      for (unsigned i = 0; i < n; ++i)
         if (at + (i + 1) * bits / 8 <= slot[2])
            out->c[i] = model_read(model_bytes(m, base + at + i * bits / 8, bits / 8), bits);
      return;
   }
   case nir_intrinsic_load_shared: {
      const uint32_t at = a->c[0].u32 + nir_intrinsic_base(in);
      MODEL_CHECK(at + n * bits / 8 <= MODEL_SHARED);
      model_touch(m, t, at, n * bits / 8, false);
      for (unsigned i = 0; i < n; ++i)
         out->c[i] = model_read(m->shared + at + i * bits / 8, bits);
      return;
   }
   case nir_intrinsic_store_shared: {
      const unsigned size = in->src[0].ssa->bit_size / 8;
      const uint32_t at = b->c[0].u32 + nir_intrinsic_base(in);
      MODEL_CHECK(at + in->src[0].ssa->num_components * size <= MODEL_SHARED);
      MODEL_CHECK(!(at % size));
      u_foreach_bit(i, nir_intrinsic_write_mask(in)) {
         memcpy(m->shared + at + i * size, &a->c[i], size);
         model_touch(m, t, at + i * size, size, true);
      }
      return;
   }
   case nir_intrinsic_load_deref: {
      const struct model_value *v = model_var(m, t, in->src[0]);
      if (v)
         *out = *v;
      return;
   }
   case nir_intrinsic_store_deref: {
      struct model_value *v = model_var(m, t, in->src[0]);
      u_foreach_bit(i, v ? nir_intrinsic_write_mask(in) : 0)
         v->c[i] = b->c[i];
      return;
   }
   case nir_intrinsic_bindless_image_size: {
      MODEL_CHECK(a->c[0].u32 < MODEL_HEAP && m->heap[a->c[0].u32]);
      const struct model_texture *image = m->heap[a->c[0].u32];
      out->c[0].u32 = image->width, out->c[1].u32 = image->height, out->c[2].u32 = image->layers;
      return;
   }
   case nir_intrinsic_bindless_image_store: {
      MODEL_CHECK(a->c[0].u32 < MODEL_HEAP && m->heap[a->c[0].u32]);
      const struct model_texture *image = m->heap[a->c[0].u32];
      const struct model_value *value = model_src(m, t, in->src[3]);
      const unsigned layer = nir_intrinsic_image_array(in) ? b->c[2].u32 : 0;
      MODEL_CHECK(nir_intrinsic_image_dim(in) == GLSL_SAMPLER_DIM_2D);
      if (b->c[0].u32 >= image->width || b->c[1].u32 >= image->height || layer >= image->layers)
         return;
      float *texel = image->texel + 4 * (((size_t)layer * image->height + b->c[1].u32) * image->width + b->c[0].u32);
      for (unsigned i = 0; i < 4; ++i)
         texel[i] = in->src[3].ssa->bit_size == 16 ? _mesa_half_to_float(value->c[i].u16) :
                                                    _mesa_half_to_float(_mesa_float_to_half(value->c[i].f32));
      m->stores++;
      return;
   }
   default:
      fprintf(stderr, "compute model: intrinsic %s\n", nir_intrinsic_infos[in->intrinsic].name);
      abort();
   }
}

static float
model_rcp(const struct model *m, float x)
{
   const float r = 1.0f / x;
   int exponent;
   const float mantissa = fabsf(frexpf(x, &exponent));
   if (!isnormal(x) || !isnormal(r) || mantissa == 0.5f)
      return r; /* exact */
   if (m->ulps)
      return nextafterf(r, m->ulps < 0 ? 0.0f : copysignf(INFINITY, r));
   return mantissa == 2016.0f / 2048 || mantissa == 30.0f / 32 ? nextafterf(r, 0.0f) : r;
}

static void
model_alu(struct model *m, const bool *live, nir_alu_instr *alu)
{
   const nir_op_info *info = &nir_op_infos[alu->op];
   unsigned bits = nir_alu_type_get_type_size(info->output_type) ? 0 : alu->def.bit_size;
   for (unsigned i = 0; !bits && i < info->num_inputs; ++i)
      if (!nir_alu_type_get_type_size(info->input_types[i]))
         bits = alu->src[i].src.ssa->bit_size;
   for (unsigned t = 0; t < m->threads; ++t) {
      if (!live[t])
         continue;
      nir_const_value value[NIR_ALU_MAX_INPUTS][NIR_MAX_VEC_COMPONENTS], *srcs[NIR_ALU_MAX_INPUTS];
      nir_const_value dst[NIR_MAX_VEC_COMPONENTS];
      memset(value, 0, sizeof(value));
      memset(dst, 0, sizeof(dst));
      for (unsigned i = 0; i < info->num_inputs; ++i) {
         for (unsigned c = 0; c < nir_ssa_alu_instr_src_components(alu, i); ++c)
            value[i][c] = m->ssa[t][alu->src[i].src.ssa->index].c[alu->src[i].swizzle[c]];
         srcs[i] = value[i];
      }
      if (alu->op == nir_op_frcp && alu->def.bit_size == 32) {
         for (unsigned c = 0; c < alu->def.num_components; ++c)
            dst[c].f32 = model_rcp(m, value[0][c].f32);
         memcpy(m->ssa[t][alu->def.index].c, dst, sizeof(struct model_value));
         continue;
      }
      /* The device clamps a float outside the integer type; C leaves it undefined. */
      if (alu->op == nir_op_f2u32) {
         for (unsigned c = 0; c < alu->def.num_components; ++c) {
            const double f = nir_const_value_as_float(value[0][c], alu->src[0].src.ssa->bit_size);
            dst[c].u32 = !(f > 0) ? 0 : f >= 4294967296.0 ? UINT32_MAX : (uint32_t)f;
         }
         memcpy(m->ssa[t][alu->def.index].c, dst, sizeof(struct model_value));
         continue;
      }
      nir_eval_const_opcode(alu->op, dst, NULL, alu->def.num_components, bits ? bits : 32, srcs,
                            m->nir->info.float_controls_execution_mode);
      memcpy(m->ssa[t][alu->def.index].c, dst, sizeof(struct model_value));
   }
}

static void
model_block(struct model *m, nir_block *block, const bool *mask)
{
   bool live[MODEL_THREADS];
   unsigned n = 0;
   for (unsigned t = 0; t < m->threads; ++t)
      n += live[t] = mask[t] && !m->broken[t] && !m->continued[t];
   if (!n)
      return;
   /* The phis of a block read their sources together. */
   for (unsigned t = 0; t < m->threads; ++t) {
      struct model_value next[64];
      unsigned count = 0;
      if (!live[t])
         continue;
      nir_foreach_phi(phi, block) {
         bool found = false;
         MODEL_CHECK(count < 64);
         nir_foreach_phi_src(src, phi) {
            if (src->pred == m->prev[t])
               next[count] = *model_src(m, t, src->src), found = true;
         }
         MODEL_CHECK(found);
         count++;
      }
      count = 0;
      nir_foreach_phi(phi, block)
         m->ssa[t][phi->def.index] = next[count++];
      m->prev[t] = block;
   }
   nir_foreach_instr(instr, block) {
      m->instructions += n;
      switch (instr->type) {
      case nir_instr_type_phi:
      case nir_instr_type_deref:
      case nir_instr_type_undef: /* the ssa values start as zero */
         break;
      case nir_instr_type_load_const: {
         const nir_load_const_instr *lc = nir_instr_as_load_const(instr);
         for (unsigned t = 0; t < m->threads; ++t)
            memcpy(m->ssa[t][lc->def.index].c, lc->value, lc->def.num_components * sizeof(nir_const_value));
         break;
      }
      case nir_instr_type_alu:
         model_alu(m, live, nir_instr_as_alu(instr));
         break;
      case nir_instr_type_tex: {
         nir_tex_instr *tex = nir_instr_as_tex(instr);
         for (unsigned t = 0; t < m->threads; ++t)
            if (live[t]) {
               struct model_value out;
               memset(&out, 0, sizeof(out));
               model_tex(m, t, tex, &out);
               m->ssa[t][tex->def.index] = out;
            }
         break;
      }
      case nir_instr_type_intrinsic: {
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic == nir_intrinsic_barrier) {
            if (nir_intrinsic_execution_scope(in) == SCOPE_WORKGROUP)
               MODEL_CHECK(n == m->threads);
            if (nir_intrinsic_memory_modes(in) & nir_var_mem_shared) {
               if (nir_intrinsic_execution_scope(in) == SCOPE_WORKGROUP)
                  memset(m->touched, 0, sizeof(m->touched));
               else if (nir_intrinsic_execution_scope(in) == SCOPE_SUBGROUP)
                  m->step++;
            }
            break;
         }
         struct model_value out[MODEL_THREADS];
         memset(out, 0, sizeof(out));
         for (unsigned t = 0; t < m->threads; ++t)
            if (live[t])
               model_intrinsic(m, t, in, live, &out[t]);
         if (nir_intrinsic_infos[in->intrinsic].has_dest)
            for (unsigned t = 0; t < m->threads; ++t)
               if (live[t])
                  m->ssa[t][in->def.index] = out[t];
         break;
      }
      case nir_instr_type_jump: {
         const nir_jump_type type = nir_instr_as_jump(instr)->type;
         MODEL_CHECK(type == nir_jump_break || type == nir_jump_continue);
         for (unsigned t = 0; t < m->threads; ++t)
            if (live[t])
               (type == nir_jump_break ? m->broken : m->continued)[t] = true;
         break;
      }
      default:
         MODEL_CHECK(!"instruction type");
      }
   }
}

static void
model_cf(struct model *m, struct exec_list *list, const bool *mask)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      switch (node->type) {
      case nir_cf_node_block:
         model_block(m, nir_cf_node_as_block(node), mask);
         break;
      case nir_cf_node_if: {
         nir_if *branch = nir_cf_node_as_if(node);
         bool yes[MODEL_THREADS], no[MODEL_THREADS];
         for (unsigned t = 0; t < m->threads; ++t) {
            const bool on = mask[t] && !m->broken[t] && !m->continued[t];
            const bool cond = m->ssa[t][branch->condition.ssa->index].c[0].b;
            yes[t] = on && cond, no[t] = on && !cond;
         }
         model_cf(m, &branch->then_list, yes);
         model_cf(m, &branch->else_list, no);
         break;
      }
      case nir_cf_node_loop: {
         nir_loop *loop = nir_cf_node_as_loop(node);
         bool broken[MODEL_THREADS], continued[MODEL_THREADS], entered[MODEL_THREADS], again = false;
         MODEL_CHECK(!nir_loop_has_continue_construct(loop));
         memcpy(broken, m->broken, sizeof(broken));
         memcpy(continued, m->continued, sizeof(continued));
         for (unsigned t = 0; t < m->threads; ++t)
            again |= entered[t] = mask[t] && !broken[t] && !continued[t];
         for (unsigned guard = 0; again; ++guard) {
            MODEL_CHECK(guard < 1u << 20);
            memset(m->continued, 0, sizeof(m->continued));
            model_cf(m, &loop->body, entered);
            again = false;
            for (unsigned t = 0; t < m->threads; ++t)
               again |= entered[t] && !m->broken[t];
         }
         memcpy(m->broken, broken, sizeof(broken));
         memcpy(m->continued, continued, sizeof(continued));
         break;
      }
      default:
         MODEL_CHECK(!"control flow");
      }
   }
}

/* `nir` is a clone of the shader ir3 received. The caller holds a reference on
 * the glsl type singleton from before the compile until model_end. */
static void
model_begin(struct model *m, nir_shader *nir, unsigned subgroup, uint32_t views)
{
   memset(m, 0, sizeof(*m));
   m->nir = nir;
   m->impl = nir_shader_get_entrypoint(nir);
   nir_index_blocks(m->impl);
   nir_index_ssa_defs(m->impl);
   m->subgroup = subgroup;
   m->threads = nir->info.workgroup_size[0] * nir->info.workgroup_size[1] * nir->info.workgroup_size[2];
   MODEL_CHECK(m->threads <= MODEL_THREADS && nir->info.shared_size <= MODEL_SHARED);
   for (unsigned t = 0; t < m->threads; ++t)
      MODEL_CHECK((m->ssa[t] = calloc(m->impl->ssa_alloc, sizeof(struct model_value))));
   unsigned rank = 0;
   u_foreach_bit(slot, views)
      m->view[rank++] = slot;
   static uint32_t linear_views[64];
   const uint64_t table = model_map(m, linear_views, sizeof(linear_views));
   m->air[PIANO_DIRECT_LINEAR_VIEWS_DWORD] = (uint32_t)table;
   m->air[PIANO_DIRECT_LINEAR_VIEWS_DWORD + 1] = table >> 32;
   m->air[PIANO_DIRECT_LINEAR_VIEWS_DWORD + 2] = sizeof(linear_views);
   m->arguments[0] = model_map(m, m->root, sizeof(m->root));
   m->root[1][0] = model_map(m, m->sink, sizeof(m->sink));
}

static void
model_group(struct model *m, unsigned x, unsigned y, unsigned z)
{
   bool all[MODEL_THREADS];
   m->group[0] = x, m->group[1] = y, m->group[2] = z;
   for (unsigned t = 0; t < m->threads; ++t)
      all[t] = true, m->prev[t] = NULL;
   memset(m->broken, 0, sizeof(m->broken));
   memset(m->continued, 0, sizeof(m->continued));
   memset(m->shared, 0, sizeof(m->shared));
   memset(m->touched, 0, sizeof(m->touched));
   memset(m->var, 0, sizeof(m->var));
   model_cf(m, &m->impl->body, all);
}

static void
model_end(struct model *m)
{
   for (unsigned t = 0; t < m->threads; ++t)
      free(m->ssa[t]);
}
#endif
