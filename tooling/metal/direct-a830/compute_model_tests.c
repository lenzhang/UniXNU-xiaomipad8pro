/* SPDX-License-Identifier: MIT */
/* Compute kernels compiled as an application's are (translator, then this
 * compiler) and run on the software model: what a dispatch writes, checked
 * against what Metal specifies.
 *
 *   compute_model_tests CASE METALLIB */
#include "nir.h"
#include "ir3/ir3_shader.h"

/* The shader ir3 received last: the variant the compiler keeps. */
static nir_shader *received;

static struct ir3_shader *
model_capture(struct ir3_compiler *ir3, nir_shader *nir, const struct ir3_shader_options *options)
{
   ralloc_free(received);
   received = nir_shader_clone(NULL, nir);
   return ir3_shader_from_nir(ir3, nir, options);
}

#define ir3_shader_from_nir model_capture
#include "compiler.c"
#undef ir3_shader_from_nir
#include "compute_model.h"

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%d: %s\n", __LINE__, #test); exit(1); } } while (0)

enum { METAL_INT = 29, METAL_BOOL = 53, SOURCE = 64 };

struct kernel {
   uint32_t isam;
   uint32_t bound; /* the word of the sampler in slot 0 */
   uint32_t subgroup, views;
   uint32_t sampler[MODEL_HEAP];
   int slot[MODEL_HEAP];
};

static int
compile_kernel(void *context, const uint32_t *words, size_t count, const char *entry,
               const struct piano_direct_air_abi *abi)
{
   struct kernel *k = context;
   for (unsigned h = 0; h < MODEL_HEAP; ++h)
      k->slot[h] = -1;
   for (size_t i = 0; i < abi->descriptor_count; ++i) {
      const struct piano_direct_descriptor *d = &abi->descriptors[i];
      CHECK(d->heap_index < MODEL_HEAP);
      k->slot[d->heap_index] = d->texture_slot;
      k->sampler[d->heap_index] = d->sampler_slot == UINT32_MAX ? d->sampler_state : k->bound;
   }
   /* As the engine specializes a dispatch to the sampler it binds. */
   struct piano_direct_spec specs[16];
   struct piano_direct_air_abi specialized = *abi;
   CHECK(abi->spec_count <= ARRAY_SIZE(specs));
   for (size_t i = 0; i < abi->spec_count; ++i) {
      specs[i] = abi->specs[i];
      if (specs[i].kind == PIANO_DIRECT_SPEC_SAMPLER_STATE)
         specs[i].value = piano_direct_sampler_state(k->bound, specs[i].mask);
   }
   specialized.specs = specs;
   struct piano_direct_shader shader;
   const char *error = NULL;
   if (piano_direct_compile_grid_partition(PIANO_GPU_CHIP_ID, 0x1fffffffff000ull, words, count, entry, &specialized, k->isam,
                                           PIANO_GRID_WHOLE, &shader, &error)) {
      fprintf(stderr, "%s: %s\n", entry, error);
      return -1;
   }
   k->subgroup = shader.subgroup_size;
   k->views = shader.isam_bindings;
   free(shader.binary);
   return 0;
}

static struct kernel
build(const char *path, const char *entry, const uint32_t local[3], uint32_t isam, uint32_t bound,
      const struct piano_direct_function_constant *constants, size_t constant_count)
{
   struct kernel k = {.isam = isam, .bound = bound};
   FILE *file = fopen(path, "rb");
   CHECK(file && !fseek(file, 0, SEEK_END));
   const long size = ftell(file);
   uint8_t *bytes = malloc(size);
   char error[1024] = "";
   rewind(file);
   CHECK(size > 0 && bytes && fread(bytes, 1, size, file) == (size_t)size);
   fclose(file);
   if (piano_direct_translate_linked_air(bytes, size, entry, local, false, constants, constant_count, NULL, 0,
                                         piano_direct_compute_capabilities(PIANO_GPU_CHIP_ID), compile_kernel, &k,
                                         error, sizeof(error))) {
      fprintf(stderr, "%s: %s\n", entry, error);
      exit(1);
   }
   free(bytes);
   CHECK(received);
   return k;
}

/* W-223, fault 1. Four biases of four halves in a buffer of just their 32
 * bytes: each thread reads its own eight bytes, the last ones included. With
 * `wide` the same load reads four biases of four floats. */
static unsigned
merged_bias(const char *path)
{
   static struct model m;
   const uint32_t local[3] = {4, 1, 1};
   unsigned wrong = 0;
   for (unsigned run = 0; run < 4; ++run) {
      const uint8_t wide = run & 1;
      const struct piano_direct_function_constant constant = {
         .index = 0, .metal_data_type = METAL_BOOL, .bytes = &wide, .length = 1,
      };
      const struct kernel k = build(path, "merged_bias", local, run & 2 ? UINT32_MAX : 0, 0, &constant, 1);
      uint16_t half_bias[16];
      float float_bias[16], out[4][4];
      for (unsigned i = 0; i < 16; ++i)
         half_bias[i] = _mesa_float_to_half(float_bias[i] = 1.0f + i);
      memset(out, 0xff, sizeof(out));
      model_begin(&m, received, k.subgroup, k.views);
      if (wide)
         model_buffer(&m, 28, float_bias, sizeof(float_bias));
      else
         model_buffer(&m, 28, half_bias, sizeof(half_bias));
      model_buffer(&m, 0, out, sizeof(out));
      model_group(&m, 0, 0, 0);
      model_end(&m);
      for (unsigned i = 0; i < 4; ++i)
         for (unsigned c = 0; c < 4; ++c) {
            const float want = 1.0f + 4 * i + c;
            if (out[i][c] == want)
               continue;
            fprintf(stderr, "merged-bias: %s, %s: bias %u lane %u is %g, not %g\n", wide ? "float4" : "half4",
                    run & 2 ? "buffer view" : "global load", i, c, out[i][c], want);
            wrong++;
         }
   }
   return wrong;
}

/* Every alternative of a merged read, each over a buffer of just the bytes its
 * four threads read: a read past the last element's own is one past the end. */
static unsigned
merged_widths(const char *path)
{
   static const struct {
      const char *entry, *name;
      int kind;
      unsigned step, first, lanes; /* in halves; lanes past `lanes` are zero */
   } reads[] = {
      {"merged_widths", "float4", 0, 8, 0, 4},
      {"merged_widths", "half4", 1, 4, 0, 4},
      {"merged_widths", "half2", 2, 2, 0, 2},
      {"merged_widths", "half", 3, 1, 0, 1},
      {"merged_widths", "packed half4", 4, 4, 1, 4},
      {"merged_halves", "half4 of half4", 0, 4, 0, 4},
      {"merged_halves", "half2 of half4", 1, 2, 0, 2},
   };
   static struct model m;
   const uint32_t local[3] = {4, 1, 1};
   unsigned wrong = 0;
   for (unsigned run = 0; run < 2 * ARRAY_SIZE(reads); ++run) {
      const unsigned r = run / 2, step = reads[r].step, lanes = reads[r].lanes;
      const struct piano_direct_function_constant constant = {
         .index = 1, .metal_data_type = METAL_INT, .bytes = (const uint8_t *)&reads[r].kind, .length = sizeof(reads[r].kind),
      };
      const struct kernel k = build(path, reads[r].entry, local, run & 1 ? UINT32_MAX : 0, 0, &constant, 1);
      uint16_t halves[18];
      float floats[16], out[4][4];
      for (unsigned i = 0; i < ARRAY_SIZE(halves); ++i)
         halves[i] = _mesa_float_to_half(1.0f + i);
      for (unsigned i = 0; i < ARRAY_SIZE(floats); ++i)
         floats[i] = 1.0f + i;
      memset(out, 0xff, sizeof(out));
      model_begin(&m, received, k.subgroup, k.views);
      if (step == 8)
         model_buffer(&m, 28, floats, sizeof(floats));
      else
         /* A read less aligned than a word is of whole words: 34 bytes are bound as 36. */
         model_buffer(&m, 28, halves, ALIGN_POT((reads[r].first + 4 * step) * sizeof(halves[0]), 4));
      model_buffer(&m, 0, out, sizeof(out));
      model_group(&m, 0, 0, 0);
      model_end(&m);
      for (unsigned i = 0; i < 4; ++i)
         for (unsigned c = 0; c < 4; ++c) {
            const unsigned at = reads[r].first + i * MIN2(step, 4) + (lanes > 1 ? c : 0);
            const float want = c < lanes || lanes == 1 ? 1.0f + at : 0.0f;
            if (out[i][c] == want)
               continue;
            fprintf(stderr, "merged-bias: %s, %s: element %u lane %u is %g, not %g\n", reads[r].name,
                    run & 1 ? "buffer view" : "global load", i, c, out[i][c], want);
            wrong++;
         }
   }
   return wrong;
}

/* W-223, fault 2. Every column and row of an image whose texels hold their own
 * position, and two texels past each edge, which read zero, or the edge's texel
 * where a bound sampler clamps to it. Under the word of a linear sampler the
 * coordinate must stay on the texel's edge, whose two sides that filter weighs:
 * the model, which samples nearest, then reads the texel before wherever the
 * reciprocal falls short. An integer texture is not filtered under that word. */
static unsigned
pixel_reads(const char *path)
{
   static const unsigned sizes[][2] = {{2016, 4}, {4, 1512}, {76, 56}};
   static struct model m;
   const uint32_t local[3] = {4, 4, 1};
   unsigned wrong = 0;
   enum { PIXEL = 1, LINEAR = 6, ANISOTROPIC = 1 << 21, ZERO_S = 4 << 5, ZERO_T = 4 << 8 }; /* sampler_word() */
   static const struct {
      const char *name;
      uint32_t bound;
   } entries[] = {
      {"pixel_reads"},
      {"pixel_reads_offset"},
      {"pixel_reads_bound", PIXEL},
      {"pixel_reads_bound", PIXEL | ZERO_S | ZERO_T},
      {"pixel_reads_bound", PIXEL | LINEAR},
      {"pixel_reads_integer", PIXEL | LINEAR},
   };
   /* A normalized sampler, linear or not, is the state 0 the pipeline is compiled for. */
   CHECK(piano_direct_sampler_state(LINEAR, PIXEL | LINEAR) == 0);
   CHECK(piano_direct_sampler_state(PIXEL | ZERO_S, PIXEL | LINEAR) == PIXEL);
   CHECK(piano_direct_sampler_state(PIXEL | LINEAR, PIXEL | LINEAR) == (PIXEL | LINEAR));
   CHECK(piano_direct_sampler_state(LINEAR, PIXEL | LINEAR | ANISOTROPIC) == LINEAR);
   for (unsigned entry = 0; entry < ARRAY_SIZE(entries); ++entry) {
      const char *const name = entries[entry].name;
      const bool edge = entries[entry].bound && !(entries[entry].bound & ZERO_S);
      const bool linear = entries[entry].bound & LINEAR && strcmp(name, "pixel_reads_integer");
      const struct kernel k = build(path, name, local, UINT32_MAX, entries[entry].bound, NULL, 0);
      for (unsigned run = 0; run < 3 * ARRAY_SIZE(sizes); ++run) {
         const unsigned w = sizes[run / 3][0], h = sizes[run / 3][1];
         const int ulps = (int)(run % 3) - 1;
         struct model_texture in = {.width = w, .height = h, .layers = 1};
         struct model_texture out = {.width = w + 4, .height = h + 4, .layers = 1};
         int16_t origin[2] = {-2, -2};
         unsigned bad = 0;
         in.texel = calloc(w * h, 4 * sizeof(float));
         out.texel = malloc((size_t)out.width * out.height * 4 * sizeof(float));
         CHECK(in.texel && out.texel);
         for (unsigned i = 0; i < w * h; ++i) {
            in.texel[4 * i] = i % w;
            in.texel[4 * i + 1] = i / w;
            in.texel[4 * i + 2] = in.texel[4 * i + 3] = 1.0f;
         }
         for (unsigned i = 0; i < 4 * out.width * out.height; ++i)
            out.texel[i] = -1.0f;
         model_begin(&m, received, k.subgroup, k.views);
         m.ulps = ulps;
         model_buffer(&m, 30, origin, sizeof(origin));
         for (unsigned i = 0; i < MODEL_HEAP; ++i) {
            if (k.slot[i] == SOURCE) {
               in.sampler = k.sampler[i] & ~LINEAR;
               m.heap[i] = &in;
            } else if (k.slot[i] == 0) {
               m.heap[i] = &out;
            }
         }
         for (unsigned y = 0; y < out.height; y += 4)
            for (unsigned x = 0; x < out.width; x += 4)
               model_group(&m, x / 4, y / 4, 0);
         model_end(&m);
         for (unsigned i = 0; i < out.width * out.height; ++i) {
            int x = (int)(i % out.width) - 2, y = (int)(i / out.width) - 2;
            if (edge)
               x = CLAMP(x, 0, (int)w - 1), y = CLAMP(y, 0, (int)h - 1);
            const bool inside = x >= 0 && y >= 0 && x < (int)w && y < (int)h;
            const float *t = &out.texel[4 * i];
            if (t[0] == (inside ? x : 0) && t[1] == (inside ? y : 0) && t[2] == inside && t[3] == inside)
               continue;
            if (!bad++ && !linear)
               fprintf(stderr, "%s: %u x %u, reciprocal %+d ulp: texel %d, %d reads %g, %g, %g\n", name, w, h, ulps, x,
                       y, t[0], t[1], t[2]);
         }
         if (linear) {
            bad = ulps < 0 && !bad;
            if (bad)
               fprintf(stderr, "%s: %u x %u: a linear sampler's coordinate was moved\n", name, w, h);
         } else if (bad) {
            fprintf(stderr, "%s: %u x %u, reciprocal %+d ulp: %u texels wrong\n", name, w, h, ulps, bad);
         }
         wrong += bad;
         free(in.texel);
         free(out.texel);
      }
   }
   return wrong;
}

/* Halves and bytes stored to threadgroup memory: every byte a store names, and no other, whoever
 * stores the rest of the word, and no atomic on the way. */
static unsigned
tile_fields(const char *path)
{
   static struct model m;
   const uint32_t local[3] = {8, 1, 1};
   unsigned wrong = 0;
   for (unsigned run = 0; run < 6; ++run) {
      const struct kernel k = build(path, "tile_fields", local, run & 1 ? UINT32_MAX : 0, 0, NULL, 0);
      uint32_t step = run / 2, out[104], want[104];
      uint8_t in[32];
      for (unsigned i = 0; i < ARRAY_SIZE(in); ++i)
         in[i] = 0x35 + 0x4b * i;
      memset(want, 0xa5, 64 * 4);
      memset(want + 64, 0x5a, 40 * 4);
      uint16_t *const shorts = (uint16_t *)want;
      uint8_t *const bytes = (uint8_t *)want;
      for (unsigned lane = 0; lane < 8; ++lane) {
         for (unsigned i = 0; i < 2; ++i) {
            shorts[lane * 16 + i * 2] = _mesa_float_to_half(in[lane * 4 + i] & 15);
            shorts[lane * 16 + i * 2 + 1] = _mesa_float_to_half((in[lane * 4 + i] >> 4) * 0.5f);
         }
         for (unsigned i = 0; i < 3; ++i)
            shorts[lane * 16 + 4 + i * step] = in[lane * 4 + i] * 257 + i;
         for (unsigned i = 0; i < 4; ++i)
            bytes[lane * 32 + 20 + ((i * 3 + lane) & 7)] = in[lane * 4 + i];
         const union { float f; uint32_t u; } whole = {.f = in[lane * 4]};
         shorts[lane * 16 + 9] = whole.u >> 16;
         shorts[lane * 16 + 14 + (lane & 1)] = 0;
         shorts[128 + lane] = 0x1100 * lane + 7;
         bytes[272 + lane] = 0x30 + lane;
         shorts[144 + lane * 2 + 1] = fui(in[lane * 4] * 1.1f) >> 16;
         shorts[144 + (lane ^ 1) * 2] = fui(in[lane * 4 + 1] * 1.1f) >> 16;
         memcpy(&shorts[160 + lane * 6 + (lane & 1)], in + 2 + lane * 2, 10);
      }
      memset(out, 0xff, sizeof(out));
      model_begin(&m, received, k.subgroup, k.views);
      model_buffer(&m, 0, in, sizeof(in));
      model_buffer(&m, 1, out, sizeof(out));
      model_buffer(&m, 2, &step, sizeof(step));
      model_group(&m, 0, 0, 0);
      model_end(&m);
      for (unsigned i = 0; i < ARRAY_SIZE(out); ++i)
         if (out[i] != want[i]) {
            fprintf(stderr, "tile-fields: step %u, word %u is %08x, not %08x\n", step, i, out[i], want[i]);
            wrong++;
         }
      if (m.atomics) {
         fprintf(stderr, "tile-fields: %llu atomics\n", (unsigned long long)m.atomics);
         wrong++;
      }
   }
   return wrong;
}

/* Runs of vectors that ir3 checks once (air_streams.h), over buffers that end before, inside and behind them.
 * A vector that is not wholly inside reads zero and is not written, whichever copy of the run its thread took. */
static unsigned
buffer_turns(const char *path)
{
   static struct model m;
   enum { THREADS = 64, WORDS = THREADS * 64 };
   static const char *const entries[] = {"write_turns", "copy_turns", "chain_turns", "read_turns"};
   static const uint32_t lengths[] = {WORDS * 4, WORDS * 4 - 4, WORDS * 4 - 16, WORDS * 2 + 40, 256, 252, 16, 12, 0};
   static uint32_t from[WORDS], to[WORDS], want[WORDS];
   const uint32_t local[3] = {THREADS, 1, 1}, turns = 3;
   unsigned wrong = 0;
   for (unsigned i = 0; i < WORDS; ++i)
      from[i] = 0x9e3779b9u * (i + 1);
   for (unsigned run = 0; run < 2 * ARRAY_SIZE(entries); ++run) {
      const unsigned kind = run / 2;
      const struct kernel k = build(path, entries[kind], local, run & 1 ? UINT32_MAX : 0, 0, NULL, 0);
      for (unsigned l = 0; l < ARRAY_SIZE(lengths); ++l) {
         const uint32_t length = lengths[l];
         memset(to, 0xa5, sizeof(to));
         memset(want, 0xa5, sizeof(want));
#define INSIDE(vector) (((vector) + 1) * 16 <= length)
         for (unsigned at = 0; at < THREADS; ++at)
            for (unsigned c = 0; c < 4; ++c) {
               if (kind < 2) {
                  for (unsigned i = at * 16; i < at * 16 + 16; ++i)
                     if (INSIDE(i))
                        want[i * 4 + c] = kind ? from[i * 4 + c] + at : at;
               } else if (kind == 2) {
                  uint32_t sum = at;
                  for (unsigned i = at * 8; i < (at + turns) * 8; ++i)
                     sum = sum * 3 + (INSIDE(i) ? from[i * 4 + c] : 0);
                  want[at * 4 + c] = sum;
               }
            }
#undef INSIDE
         if (kind == 3) {
            /* Only thread 5's run has the sum that is looked for. */
            memset(from, 0, sizeof(from));
            for (unsigned c = 0; c < 4; ++c)
               from[5 * 64 + c] = 0x9e3779b9;
            want[0] = length >= 5 * 256 + 16 ? 5 : want[0];
         }
         model_begin(&m, received, k.subgroup, k.views);
         model_buffer(&m, 0, kind ? from : to, length);
         if (kind)
            model_buffer(&m, 1, to, kind == 1 ? length : sizeof(to));
         if (kind == 2)
            model_buffer(&m, 2, (void *)&turns, sizeof(turns));
         model_group(&m, 0, 0, 0);
         model_end(&m);
         for (unsigned i = 0; i < WORDS; ++i)
            if (to[i] != want[i]) {
               fprintf(stderr, "buffer-turns: %s, %s, %u bytes: word %u is %08x, not %08x\n", entries[kind],
                       run & 1 ? "buffer view" : "global load", length, i, to[i], want[i]);
               wrong++;
               break;
            }
      }
   }
   return wrong;
}

/* Adjacent checked halves share one vector ISAM read, but never a result
 * mask. Check every short tail, both halves' guards and wrapped offsets. */
static unsigned
adjacent_halves(const char *path)
{
   static struct model m;
   static const uint32_t lengths[] = {0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 24, 32, 64};
   static const uint32_t offsets[] = {0, 1, 2, 3, 5, 7, 15, 31, 0x7fffffff, 0xfffffffe, 0xffffffff};
   const uint32_t local[3] = {4, 1, 1};
   uint16_t from[32];
   for (unsigned i = 0; i < ARRAY_SIZE(from); ++i)
      from[i] = 0x9e37u * (i + 1);
   unsigned wrong = 0;
   for (unsigned kind = 0; kind < 2; ++kind) {
      const struct kernel k = build(path, kind ? "separated_halves" : "adjacent_halves",
                                    local, UINT32_MAX, 0, NULL, 0);
      unsigned scalar = 0, vector = 0;
      nir_foreach_block(block, nir_shader_get_entrypoint(received)) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            scalar += in->intrinsic == nir_intrinsic_load_ssbo && in->def.bit_size == 16 &&
                      in->def.num_components == 1;
            vector += in->intrinsic == nir_intrinsic_load_ssbo && in->def.bit_size == 16 &&
                      in->def.num_components == 2;
         }
      }
      if ((kind ? scalar != 2 || vector : scalar || vector != 1)) {
         fprintf(stderr, "adjacent-halves: kind %u has %u scalar and %u vector loads\n", kind, scalar, vector);
         ++wrong;
      }
      for (unsigned l = 0; l < ARRAY_SIZE(lengths); ++l) {
         for (unsigned o = 0; o < ARRAY_SIZE(offsets); ++o) {
            uint32_t out[8], want[8] = {0};
            memset(out, 0xa5, sizeof(out));
            for (unsigned lane = 0; lane < 4; ++lane) {
               for (unsigned c = 0; c < 2; ++c) {
                  const uint32_t at = offsets[o] + 4 * lane + c * (kind + 1);
                  const uint32_t byte = 2 * at;
                  if (lengths[l] >= 2 && byte <= lengths[l] - 2)
                     want[2 * lane + c] = from[byte / 2];
               }
            }
            model_begin(&m, received, k.subgroup, k.views);
            model_buffer(&m, 0, from, lengths[l]);
            model_buffer(&m, 1, out, sizeof(out));
            model_buffer(&m, 2, (void *)&offsets[o], sizeof(offsets[o]));
            model_group(&m, 0, 0, 0);
            model_end(&m);
            for (unsigned i = 0; i < ARRAY_SIZE(out); ++i) {
               if (out[i] == want[i])
                  continue;
               fprintf(stderr, "adjacent-halves: kind %u, %u bytes, first %#x: word %u is %08x, not %08x\n",
                       kind, lengths[l], offsets[o], i, out[i], want[i]);
               ++wrong;
            }
         }
      }
   }
   return wrong;
}

int
main(int argc, char **argv)
{
   CHECK(argc == 3);
   glsl_type_singleton_init_or_ref();
   const unsigned wrong = !strcmp(argv[1], "merged-bias") ? merged_bias(argv[2]) + merged_widths(argv[2]) :
                          !strcmp(argv[1], "tile-fields") ? tile_fields(argv[2]) :
                          !strcmp(argv[1], "buffer-turns") ? buffer_turns(argv[2]) :
                          !strcmp(argv[1], "adjacent-halves") ? adjacent_halves(argv[2]) : pixel_reads(argv[2]);
   ralloc_free(received);
   glsl_type_singleton_decref();
   printf("%s: %u wrong\n", argv[1], wrong);
   return wrong != 0;
}
