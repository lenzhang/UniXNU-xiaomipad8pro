/* SPDX-License-Identifier: MIT */
/*
 * Batch-compile every function of an Apple system metallib through the same
 * Direct entries the Metal object layer uses.
 *
 * Kernels go through piano_direct_translate_linked_air
 * (the engine's compute entry) with the consumer calling
 * piano_direct_compile_air_spirv (chip PIANO_GPU_CHIP_ID, uche trap 0,
 * default threadgroup 32x1x1, no links).
 * Vertex and fragment functions use gfx_translate_stage_air and
 * gfx_compile_native_stage under the neutral single-sample profile. The
 * graphics front end synthesises the vertex descriptor from the function's
 * stage_in attributes. Both paths specialize declared constants to typed
 * zeros, except constant 125 (MPSMaxBatchSize), which receives 1: the MPS
 * texture-slot indices derive from it, and a zero batch size collapses every
 * slot onto index 0. Each stage runs in a forked child with a 10 second
 * timeout so one bad shader cannot stop the batch.
 * One TSV line is written per function:
 *   metallib  function  stage  result  failing-layer  error  metrics
 */
#include "compiler.h"
#include "gfx/DirectGraphicsCompiler.h"
#include "PianoGpuInputs.h"
#include "ir3/ir3_shader.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>

extern bool piano_air_functions(const void *bytes, size_t length, void *context,
                                void (*visit)(void *, const uint8_t *, size_t, uint32_t));
extern bool piano_air_constant_indices_typed(const void *bytes, size_t length, const char *entry,
                                             void *context,
                                             void (*visit)(void *, uint32_t, uint32_t, size_t));

static FILE *out;
static const char *metallib_path;
static uint8_t *lib_bytes;
static size_t lib_len;

struct func_list {
   char **names;
   uint32_t *stages;
   size_t count, capacity;
};

static const char *stage_name(uint32_t stage)
{
   switch (stage) {
   case 1: return "vertex";
   case 2: return "fragment";
   case 3: return "kernel";
   case 5: return "visible";
   default: return "other";
   }
}

static void sanitize(char *text)
{
   for (; *text; ++text)
      if (*text == '\t' || *text == '\n' || *text == '\r')
         *text = ' ';
}

static void emit(const char *function, const char *stage, const char *result,
                 const char *layer, const char *error, const char *metrics)
{
   char message[2048];
   snprintf(message, sizeof(message), "%s", error ? error : "");
   sanitize(message);
   fprintf(out, "%s\t%s\t%s\t%s\t%s\t%s\t%s\n",
           metallib_path, function, stage, result, layer, message, metrics ? metrics : "");
   fflush(out);
}

/* Name the failing layer of a consumer-side error (after a successful
 * translate). The markers are the exact strings compiler.c and
 * DirectGraphicsCompiler.c emit; translate-side (AIR front end) failures
 * are named "AIR->SPIR-V" by the caller, and enumeration failures by
 * main() are named "AIR-load". */
static const char *classify(const char *message)
{
   static const char *const ir3[] = {
      "ir3", "Gen8 vertex or binning", "Gen8 fragment compilation", NULL};
   static const char *const spirv_nir[] = {
      "SPIR-V import failed", "graphics SPIR-V", "SPIR-V specialization",
      "specialized shared memory", "workgroup dimensions exceed",
      "SPIR-V compute entry point", "expected logical compute SPIR-V",
      "unsupported resource declaration", "push constant offset",
      "compute push data", "image or sampler", "storage buffer dereference",
      "global atomic operation", NULL};
   for (int i = 0; ir3[i]; ++i)
      if (strstr(message, ir3[i]))
         return "ir3";
   for (int i = 0; spirv_nir[i]; ++i)
      if (strstr(message, spirv_nir[i]))
         return "SPIR-V->NIR";
   return "pipeline-ABI";
}

struct compile_ctx {
   enum gfx_stage graphics_stage;
   struct piano_direct_function_constant *constants;
   size_t constant_count, constant_capacity;
   bool constant_error;
   bool failed;
   char message[2048];
   char metrics[256];
};

/* Typed zeros for the declared function constants, with one exception:
 * constant 125 is MPSMaxBatchSize (MTL_FC_INIT_125). The MPS libraries
 * derive their texture-slot indices from it, so a zero batch size resolves
 * every slot to index 0: the live write arg plans slot 0 first and each
 * live sample on the same slot is then refused. Apps always pass a batch
 * size >= 1, so this declared constant receives the little-endian value 1
 * (an integer at every declared width) and everything else stays zero. */
#define k_mps_max_batch_size_index 125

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

/* The compute consumer: SPIR-V -> NIR -> ir3 through
 * piano_direct_compile_air_spirv, the call the engine's program builder
 * makes on translated AIR. */
static int compute_consume(void *context, const uint32_t *words, size_t count,
                           const char *entry, const struct piano_direct_air_abi *abi)
{
   struct compile_ctx *ctx = context;
   struct piano_direct_shader shader = {0};
   const char *error = NULL;
   if (piano_direct_compile_air_spirv(PIANO_GPU_CHIP_ID, 0, words, count, entry, abi,
                                      &shader, &error)) {
      ctx->failed = true;
      snprintf(ctx->message, sizeof(ctx->message), "%s",
               error ? error : "compute compile failed");
      return -1;
   }
   snprintf(ctx->metrics, sizeof(ctx->metrics),
            "bytes=%u;regs=%u+%u;subgroup=%u;local=%ux%ux%u;driver_dwords=%u",
            shader.binary_bytes, shader.full_regs, shader.half_regs,
            shader.subgroup_size, (unsigned)shader.local[0], (unsigned)shader.local[1],
            (unsigned)shader.local[2], shader.driver_dwords);
   free(shader.binary);
   return 0;
}

/* One compute attempt. The engine passes the device's ray-tracing flag to
 * every compute entry; the A830 host device carries the lit RT fuse, so
 * kernels compile with raytracing true. */
static int compile_compute(struct compile_ctx *ctx, const char *function,
                           uint32_t stage, bool raytracing)
{
   const uint32_t local[3] = {32, 1, 1}; /* default threadgroup */
   char error[2048] = {0};
   struct piano_direct_compute_caps caps = piano_direct_compute_capabilities(PIANO_GPU_CHIP_ID);
   if (piano_direct_translate_linked_air(lib_bytes, lib_len, function, local, raytracing,
                                          ctx->constants, ctx->constant_count,
                                          NULL, 0, caps, compute_consume, ctx,
                                          error, sizeof(error))) {
      if (ctx->failed) {
         emit(function, stage_name(stage), "FAIL", classify(ctx->message), ctx->message, NULL);
         return 1;
      }
      emit(function, stage_name(stage), "FAIL", "AIR->SPIR-V", error, NULL);
      return 1;
   }
   return 0;
}
/* Compile the translated stage with the same import and ir3 passes as render. */
static int gfx_consume(void *context, const struct gfx_air_stage *stage)
{
   struct compile_ctx *ctx = context;
   const char *error = NULL;
   struct gfx_native *native = gfx_compile_native_stage(ctx->graphics_stage, stage, &error);
   if (!native) {
      ctx->failed = true;
      snprintf(ctx->message, sizeof(ctx->message), "%s",
               error ? error : "graphics compile failed");
      return -1;
   }
   if (ctx->graphics_stage == GFX_VERTEX) {
      const struct ir3_shader_variant *vs = gfx_vertex(native, 0);
      const struct ir3_shader_variant *bin = gfx_vertex(native, 1);
      snprintf(ctx->metrics, sizeof(ctx->metrics), "vs=%uB/%d/%d;bin_vs=%uB/%d/%d",
               vs->info.size, vs->info.max_reg, vs->info.max_half_reg,
               bin->info.size, bin->info.max_reg, bin->info.max_half_reg);
   } else {
      const struct ir3_shader_variant *fs = gfx_fragment(native);
      snprintf(ctx->metrics, sizeof(ctx->metrics), "fs=%uB/%d/%d",
               fs->info.size, fs->info.max_reg, fs->info.max_half_reg);
   }
   gfx_free_native(native);
   return 0;
}

static int compile_graphics(struct compile_ctx *ctx, const char *function, uint32_t stage)
{
   ctx->graphics_stage = stage == 1 ? GFX_VERTEX : GFX_FRAGMENT;
   char error[2048] = {0};
   if (gfx_translate_stage_air(lib_bytes, lib_len, function, ctx->graphics_stage,
                               ctx->constants, ctx->constant_count,
                               gfx_consume, ctx, error, sizeof(error))) {
      const char *message = ctx->failed ? ctx->message : error;
      const char *note = stage == 1 && (strstr(message, "vertex attribute") ||
                                       strstr(message, "graphics attribute") ||
                                       strstr(message, "attribute location"))
                         ? "needs-vertex-descriptor" : NULL;
      emit(function, stage_name(stage), "FAIL", ctx->failed ? classify(message) : "AIR->SPIR-V",
           message, note);
      return 1;
   }
   return 0;
}

static void visit_collect(void *context, const uint8_t *name, size_t length, uint32_t stage)
{
   struct func_list *list = context;
   if (list->count == list->capacity) {
      size_t capacity = list->capacity ? list->capacity * 2 : 64;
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

/* One compile attempt per function, in its own process. The child writes
 * the function's line itself; the parent only adds the timeout and crash
 * lines. */
/* PIANO_BATCH_TIMEOUT_S: the per-function limit in seconds (default 10; a
 * loaded host makes large kernels pass it). PIANO_BATCH_ONLY: a comma-separated
 * list of function names to compile (default: all), to recheck single rows. */
static long batch_timeout_s(void)
{
   const char *v = getenv("PIANO_BATCH_TIMEOUT_S");
   long s = v ? strtol(v, NULL, 10) : 0;
   return s > 0 ? s : 10;
}

static int batch_selected(const char *name)
{
   const char *only = getenv("PIANO_BATCH_ONLY");
   if (!only || !*only)
      return 1;
   const size_t n = strlen(name);
   for (const char *p = only; *p;) {
      const char *e = strchr(p, ',');
      const size_t l = e ? (size_t)(e - p) : strlen(p);
      if (l == n && !strncmp(p, name, n))
         return 1;
      if (!e)
         break;
      p = e + 1;
   }
   return 0;
}

static void run_function(const char *name, uint32_t stage)
{
   if (!batch_selected(name))
      return;
   if (stage == 5) {
      emit(name, stage_name(stage), "SKIP", "stage",
           "function-table entry, not a stage", NULL);
      return;
   }
   struct compile_ctx *ctx = calloc(1, sizeof(*ctx));
   if (!ctx) {
      emit(name, stage_name(stage), "FAIL", "driver", "out of memory", NULL);
      return;
   }
   fflush(out); /* the child must inherit an empty stdout buffer */
   pid_t pid = fork();
   if (pid < 0) {
      emit(name, stage_name(stage), "FAIL", "driver", "fork failed", NULL);
      free(ctx);
      return;
   }
   if (pid == 0) {
      int ok;
      if (!piano_air_constant_indices_typed(lib_bytes, lib_len, name, ctx, collect_zero_constant) ||
          ctx->constant_error) {
         emit(name, stage_name(stage), "FAIL", "driver", "could not collect function constants", NULL);
         _exit(1);
      }
      switch (stage) {
      case 3: ok = compile_compute(ctx, name, stage, true); break;
      case 1:
      case 2: ok = compile_graphics(ctx, name, stage); break;
      default:
         emit(name, stage_name(stage), "SKIP", "stage",
              "stage outside the batch driver's kernel/vertex/fragment set", NULL);
         _exit(0);
      }
      if (ok == 0)
         emit(name, stage_name(stage), "OK", "", "", ctx->metrics);
      _exit(ok == 0 ? 0 : 1);
   }
   int status = 0, timed_out = 0;
   struct timespec start, now;
   clock_gettime(CLOCK_MONOTONIC, &start);
   for (;;) {
      if (waitpid(pid, &status, WNOHANG) == pid)
         break;
      clock_gettime(CLOCK_MONOTONIC, &now);
      const long limit = batch_timeout_s();
      if (now.tv_sec - start.tv_sec > limit ||
          (now.tv_sec - start.tv_sec == limit && now.tv_nsec - start.tv_nsec > 0)) {
         kill(pid, SIGKILL);
         waitpid(pid, &status, 0);
         timed_out = 1;
         break;
      }
      usleep(50 * 1000);
   }
   if (timed_out) {
      char reason[64];
      snprintf(reason, sizeof(reason), "per-function timeout (%ld s)", batch_timeout_s());
      emit(name, stage_name(stage), "FAIL", "timeout", reason, NULL);
   } else if (WIFSIGNALED(status)) {
      char reason[128];
      snprintf(reason, sizeof(reason), "child killed by signal %d (%s)",
               WTERMSIG(status), strsignal(WTERMSIG(status)));
      emit(name, stage_name(stage), "FAIL", "crash", reason, NULL);
   }
   free(ctx);
}

int main(int argc, char **argv)
{
   if (argc != 3) {
      fprintf(stderr, "usage: %s <input.metallib> <out.tsv>\n", argv[0]);
      return 2;
   }
   metallib_path = argv[1];
   out = fopen(argv[2], "w");
   if (!out) {
      perror(argv[2]);
      return 1;
   }
   lib_bytes = read_file(argv[1], &lib_len);
   if (!lib_bytes) {
      fprintf(stderr, "cannot read input metallib\n");
      return 1;
   }
   fputs("metallib\tfunction\tstage\tresult\tlayer\terror\tmetrics\n", out);
   struct func_list list = {0};
   if (!piano_air_functions(lib_bytes, lib_len, &list, visit_collect)) {
      /* A GPU-binary-only archive or any container the AIR front end
       * refuses: skipped per file, not counted as a function failure. */
      emit("(file)", "-", "SKIP", "AIR-load",
           "the AIR front end refused the container: no parsable AIR "
           "(GPU binaries only or unsupported metallib)", NULL);
      return 0;
   }
   for (size_t i = 0; i < list.count; ++i)
      run_function(list.names[i], list.stages[i]);
   fprintf(stderr, "%s: enumerated %zu functions\n", metallib_path, list.count);
   return 0;
}
