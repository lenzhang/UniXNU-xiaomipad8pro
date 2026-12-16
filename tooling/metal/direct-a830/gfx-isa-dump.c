/* SPDX-License-Identifier: MIT */
/*
 * Graphics ISA dump: compile one vertex or fragment stage through the engine's
 * real graphics path and print the ir3 disassembly plus the variant stats.
 *
 * The route is the same the engine's graphics pipelines use: the pinned AIR
 * translator (gfx_translate_stage_air -> link_standalone_stage, the neutral
 * single-sample profile) produces SPIR-V in memory, gfx_compile_native_stage
 * imports it through VTN and compiles the ir3 variant for chip 0x44050001.
 * The engine assembles its variant with write_disasm false and frees the ir
 * after assembly, so the disasm string is read from a second variant built
 * with keep_ir on the final variant key (including the safe_constlen trim) -
 * the same slot compiler.c's compute PIANO_DIRECT_DUMP_ISA dump uses. That
 * recreate re-assembles the engine's own finalized NIR (the disk cache is
 * disabled on this path), so the ISA printed here is the one the engine ships
 * and every stats line is the ir3 variant's own numbers.
 *
 * struct gfx_native is opaque in the graphics compiler's header; this
 * translation unit includes gfx/DirectGraphicsCompiler.c to reach the stage's
 * ir3_shader - the pattern render/DirectRenderCompiler.c uses in the engine
 * library itself.
 *
 * Input: an AIR module (.air), an MTLB metallib, or a universal (fat)
 * metallib such as QuartzCore's default.metallib - the AIR slice is extracted
 * first, the same way the frontend's airSliceOfMetallib does.
 *
 * usage: piano-direct-gfx-isa-dump <input> <vertex|fragment> [entry]
 * The entry is optional: a library with exactly one function for the stage
 * is selected automatically; otherwise the candidates are listed.
 */
#include "compiler.h"
#include "gfx/DirectGraphicsCompiler.c"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern bool piano_air_functions(const void *bytes, size_t length, void *context,
                                void (*visit)(void *, const uint8_t *, size_t, uint32_t));
extern bool piano_air_constant_indices_typed(const void *bytes, size_t length, const char *entry,
                                             void *context,
                                             void (*visit)(void *, uint32_t, uint32_t, size_t));

static const char *input_path;

struct stage_list {
   char **names;
   uint32_t *stages;
   size_t count, capacity;
};

static void visit_collect(void *context, const uint8_t *name, size_t length, uint32_t stage)
{
   struct stage_list *list = context;
   if (list->count == list->capacity) {
      size_t capacity = list->capacity ? list->capacity * 2 : 32;
      list->names = realloc(list->names, capacity * sizeof(*list->names));
      list->stages = realloc(list->stages, capacity * sizeof(*list->stages));
      if (!list->names || !list->stages) {
         fprintf(stderr, "out of memory enumerating functions\n");
         exit(2);
      }
      list->capacity = capacity;
   }
   list->names[list->count] = strndup((const char *)name, length);
   list->stages[list->count] = stage;
   ++list->count;
}

/* The frontend picks the AIR slice of a universal metallib by its CPU type
 * (0x01000017); the slice itself is an MTLB container. Borrowed from the
 * caller-owned buffer. Returns NULL when the fat header carries no AIR slice. */
static const uint8_t *air_slice_of_fat(const uint8_t *file, size_t length, size_t *slice_length)
{
   if (length < 8 || memcmp(file, "\xca\xfe\xba\xbe", 4) != 0) {
      *slice_length = length;
      return file;
   }
   if (length < 8 + 20u * ((size_t)file[4] << 24 | file[5] << 16 | file[6] << 8 | file[7]))
      return NULL;
   uint32_t count = (uint32_t)file[4] << 24 | (uint32_t)file[5] << 16 |
                    (uint32_t)file[6] << 8 | file[7];
   for (uint32_t i = 0; i < count; ++i) {
      const size_t entry = 8 + 20 * (size_t)i;
      const uint32_t cpu = (uint32_t)file[entry] << 24 | (uint32_t)file[entry + 1] << 16 |
                           (uint32_t)file[entry + 2] << 8 | file[entry + 3];
      const uint32_t offset = (uint32_t)file[entry + 8] << 24 | (uint32_t)file[entry + 9] << 16 |
                              (uint32_t)file[entry + 10] << 8 | file[entry + 11];
      const uint32_t size = (uint32_t)file[entry + 12] << 24 | (uint32_t)file[entry + 13] << 16 |
                            (uint32_t)file[entry + 14] << 8 | file[entry + 15];
      if (cpu != 0x01000017 || (uint64_t)offset + size > length ||
          memcmp(file + offset, "MTLB", 4) != 0)
         continue;
      *slice_length = size;
      return file + offset;
   }
   return NULL;
}

static uint8_t *read_file(const char *path, size_t *length)
{
   FILE *file = fopen(path, "rb");
   if (!file)
      return NULL;
   fseek(file, 0, SEEK_END);
   long bytes = ftell(file);
   rewind(file);
   if (bytes <= 0) {
      fclose(file);
      return NULL;
   }
   uint8_t *data = malloc((size_t)bytes);
   if (!data || fread(data, 1, (size_t)bytes, file) != (size_t)bytes) {
      free(data);
      fclose(file);
      return NULL;
   }
   fclose(file);
   *length = (size_t)bytes;
   return data;
}

/* Typed zeros for the declared function constants, with one exception:
 * constant 125 is MPSMaxBatchSize (MTL_FC_INIT_125), which receives 1 - the
 * batch driver's rule, kept so this dump matches its inventory rows. */
#define k_mps_max_batch_size_index 125

struct compile_ctx {
   enum gfx_stage stage;
   struct gfx_native *native;
   const char *entry;
   struct piano_direct_function_constant *constants;
   size_t constant_count, constant_capacity;
   bool constant_error;
   bool failed;
   char message[2048];
};

static void collect_zero_constant(void *context, uint32_t index, uint32_t type, size_t size)
{
   static const uint8_t zero[32] = {0};
   static uint8_t one[32];
   struct compile_ctx *ctx = context;
   if (ctx->constant_error || size > sizeof(zero)) {
      ctx->constant_error = true;
      return;
   }
   one[0] = 1; /* static storage: the remaining bytes stay zero */
   if (ctx->constant_count == ctx->constant_capacity) {
      size_t capacity = ctx->constant_capacity ? ctx->constant_capacity * 2 : 8;
      void *values = realloc(ctx->constants, capacity * sizeof(*ctx->constants));
      if (!values) {
         ctx->constant_error = true;
         return;
      }
      ctx->constants = values;
      ctx->constant_capacity = capacity;
   }
   ctx->constants[ctx->constant_count++] = (struct piano_direct_function_constant){
      .index = index, .metal_data_type = type,
      .bytes = index == k_mps_max_batch_size_index ? one : zero, .length = size,
   };
}

static void dump_variant(struct compile_ctx *ctx, const char *role,
                         const struct ir3_shader_variant *variant)
{
   struct ir3_shader_variant *v = (struct ir3_shader_variant *)(uintptr_t)variant;
   printf("\n; ==== variant %s ==== blake3=%s\n", role, v->blake3_str);

   /* Recreate the variant with keep_ir so the disasm string exists: the
    * engine's own variant was assembled with write_disasm false and its ir
    * was freed after assembly. The same final key (trim included) re-assembles
    * the engine's finalized NIR on this shader, so the ISA and stats match
    * the engine's variant exactly. ralloc_free before gfx_free_native: a
    * variant created with a NULL mem_ctx hangs off the root context. */
   struct ir3_shader_variant *dump =
      ir3_shader_create_variant(ctx->native->stages[ctx->stage].shader, &v->key, true);
   const struct ir3_shader_variant *source =
      strcmp(role, "binning_vertex") == 0 ? (dump ? dump->binning : NULL) : dump;
   if (source && source->disasm_info.disasm) {
      fputs(source->disasm_info.disasm, stdout);
   } else {
      ctx->failed = true;
      snprintf(ctx->message, sizeof(ctx->message),
               "%s: no disasm string on the keep_ir variant", role);
   }
   if (dump)
      ralloc_free(dump);

   printf("; stats entry=%s variant=%s instrs=%u nops=%u non_nops=%u mov=%u cov=%u\n",
          ctx->entry, role, v->info.instrs_count, v->info.nops_count,
          v->info.instrs_count >= v->info.nops_count
             ? v->info.instrs_count - v->info.nops_count : 0,
          v->info.mov_count, v->info.cov_count);
   printf("; stats sizedwords=%u instruction_units=%u binary_bytes=%u instrlen=%u\n",
          v->info.sizedwords, v->info.size / 128, v->info.size, v->instrlen);
   printf("; stats full_regs=%d half_regs=%d constlen=%u branchstack_hw=%u\n",
          v->info.max_reg + 1, v->info.max_half_reg + 1, v->constlen,
          ir3_shader_branchstack_hw(v));
   printf("; stats ss=%u sy=%u sstall=%u systall=%u loops=%u max_waves=%d"
          " subgroup=%u double_threadsize=%d\n",
          v->info.ss, v->info.sy, v->info.sstall, v->info.systall, v->info.loops,
          v->info.max_waves, v->info.subgroup_size, (int)v->info.double_threadsize);
   printf("; stats preamble_instrs=%u early_preamble=%d cat=%u,%u,%u,%u,%u,%u,%u,%u\n",
          v->info.preamble_instrs_count, (int)v->info.early_preamble,
          v->info.instrs_per_cat[0], v->info.instrs_per_cat[1], v->info.instrs_per_cat[2],
          v->info.instrs_per_cat[3], v->info.instrs_per_cat[4], v->info.instrs_per_cat[5],
          v->info.instrs_per_cat[6], v->info.instrs_per_cat[7]);
   printf("; stats pvtmem_bytes=%u data_slot=%d data_words=%u\n",
          v->pvtmem_size, gfx_data_slot(ctx->native, ctx->stage),
          gfx_data_words(ctx->native, ctx->stage));
}

/* The stage consumer: the same compile the engine's graphics pipeline makes,
 * followed by the disassembly and stats. The translated stage data is only
 * borrowed for the callback, so the compile must happen here. */
static int gfx_consume(void *context, const struct gfx_air_stage *stage)
{
   struct compile_ctx *ctx = context;
   const char *error = NULL;
   ctx->native = gfx_compile_native_stage(ctx->stage, stage, &error);
   if (!ctx->native) {
      ctx->failed = true;
      snprintf(ctx->message, sizeof(ctx->message), "%s",
               error ? error : "graphics compile failed");
      return -1;
   }
   if (ctx->stage == GFX_VERTEX) {
      dump_variant(ctx, "vertex", gfx_vertex(ctx->native, 0));
      dump_variant(ctx, "binning_vertex", gfx_vertex(ctx->native, 1));
   } else {
      dump_variant(ctx, "fragment", gfx_fragment(ctx->native));
   }
   gfx_free_native(ctx->native);
   ctx->native = NULL;
   return ctx->failed ? -1 : 0;
}

int main(int argc, char **argv)
{
   if (argc < 3 || argc > 4) {
      fprintf(stderr, "usage: %s <input.air|input.metallib> <vertex|fragment> [entry]\n",
              argv[0]);
      return 2;
   }
   input_path = argv[1];
   const enum gfx_stage stage =
      strcmp(argv[2], "vertex") == 0 ? GFX_VERTEX :
      strcmp(argv[2], "fragment") == 0 ? GFX_FRAGMENT : (enum gfx_stage)-1;
   if ((int)stage == -1) {
      fprintf(stderr, "stage must be vertex or fragment\n");
      return 2;
   }
   size_t file_len = 0;
   uint8_t *file = read_file(input_path, &file_len);
   if (!file) {
      fprintf(stderr, "cannot read %s\n", input_path);
      return 1;
   }
   size_t slice_len = 0;
   const uint8_t *slice = air_slice_of_fat(file, file_len, &slice_len);
   if (!slice) {
      fprintf(stderr, "%s: no AIR slice (CPU type 0x01000017) in the fat container\n",
              input_path);
      return 1;
   }
   struct compile_ctx *ctx = calloc(1, sizeof(*ctx));
   ctx->stage = stage;

   const char *entry = argc > 3 ? argv[3] : NULL;
   if (!entry) {
      struct stage_list list = {0};
      if (!piano_air_functions(slice, slice_len, &list, visit_collect)) {
         fprintf(stderr, "%s: the AIR front end refused the container\n", input_path);
         return 1;
      }
      const uint32_t wanted = stage == GFX_VERTEX ? 1 : 2;
      const char *only = NULL;
      for (size_t i = 0; i < list.count; ++i) {
         if (list.stages[i] != wanted)
            continue;
         if (only) {
            fprintf(stderr, "several %s entries, give one explicitly:\n", argv[2]);
            for (size_t j = 0; j < list.count; ++j)
               if (list.stages[j] == wanted)
                  fprintf(stderr, "  %s\n", list.names[j]);
            return 1;
         }
         only = list.names[i];
         /* stage 3 kernels and 5/6 function-table entries are not graphics stages */
      }
      if (!only) {
         fprintf(stderr, "no %s entry in the library (stages seen: 1=vertex 2=fragment "
                         "3=kernel 5=visible; enumerate with the [entry] argument)\n", argv[2]);
         return 1;
      }
      entry = only;
   }

   ctx->entry = entry;
   if (!piano_air_constant_indices_typed(slice, slice_len, entry, ctx, collect_zero_constant) ||
       ctx->constant_error) {
      fprintf(stderr, "could not collect function constants for %s\n", entry);
      return 1;
   }

   printf("; gfx-isa-dump input=%s input_bytes=%zu entry=%s stage=%s\n",
          input_path, file_len, entry, argv[2]);
   printf("; route: gfx_translate_stage_air (pinned metal2vulkan, neutral single-sample\n");
   printf(";        profile) -> gfx_compile_native_stage (chip 0x44050001) -> VTN -> ir3\n");

   char error[2048] = {0};
   const int result = gfx_translate_stage_air(slice, slice_len, entry, (uint32_t)stage,
                                              ctx->constants, ctx->constant_count,
                                              gfx_consume, ctx, error, sizeof(error));
   if (result != 0) {
      fprintf(stderr, "%s\n", ctx->failed ? ctx->message : error);
      return 1;
   }
   return 0;
}
