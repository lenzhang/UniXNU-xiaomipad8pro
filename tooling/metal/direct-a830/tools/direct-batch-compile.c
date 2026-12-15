/* SPDX-License-Identifier: MIT */
/*
 * Batch-compile every function of an Apple system metallib through the same
 * Direct entries the Metal object layer uses.
 *
 * Kernels go through piano_direct_translate_linked_air
 * (the engine's compute entry) with the consumer calling
 * piano_direct_compile_air_spirv (chip PIANO_GPU_CHIP_ID, uche trap 0,
 * default threadgroup 32x1x1, no function-constant values, no links).
 * Vertex and fragment functions are paired with an in-house stub stage on
 * the opposite side (tools/stub-shaders.metal: position-only vertex,
 * constant-colour fragment) and compiled through
 * piano_render_cached_translate_air plus piano_render_compile_native with a
 * neutral pipeline description (one BGRA8Unorm colour attachment, no depth,
 * one sample, ordinary texture classes). The graphics front end
 * synthesises the vertex descriptor from the function's stage_in
 * attributes; failures that name a vertex attribute are annotated as
 * needing that synthesised descriptor. Every function runs in a forked
 * child with a 10 second timeout so one bad shader cannot stop the batch.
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

/* Exported by libpiano_a830_direct.dylib (the AIR crate, the render cache
 * and the graphics compiler): the same entries the Metal object layer
 * calls (c179 DirectMetal.inc / DirectCompute.inc / DirectRender.inc). */
extern bool piano_air_functions(const void *bytes, size_t length, void *context,
                                void (*visit)(void *, const uint8_t *, size_t, uint32_t));
extern int piano_render_cached_translate_air(const uint8_t *vs, size_t vs_bytes,
                                             const uint8_t *fs, size_t fs_bytes,
                                             const char *vertex, const char *fragment,
                                             const struct gfx_air_options *options,
                                             gfx_air_consumer consume, void *context,
                                             char *error, size_t capacity);
extern struct gfx_native *piano_render_compile_native(const struct gfx_air_stage *vs,
                                                      const struct gfx_air_stage *fs,
                                                      const uint32_t xr[2],
                                                      const char **error);

/* Entry names from tools/stub-shaders.metal. */
enum { STUB_VERTEX = 0, STUB_FRAGMENT = 1 };
static const char *const stub_entries[2] = {"stub_vertex", "stub_fragment"};

/* MTLPixelFormatBGRA8Unorm from the macOS Metal SDK headers. */
enum { NEUTRAL_COLOR_FORMAT = 80 };

static FILE *out;
static const char *metallib_path;
static uint8_t *lib_bytes;
static size_t lib_len;
static uint8_t *stub_bytes;
static size_t stub_len;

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
   bool failed;
   char message[2048];
   char metrics[256];
};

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
                                          NULL, 0, NULL, 0, caps, compute_consume, ctx,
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
/* The graphics consumer: NIR -> ir3 for both stages through
 * piano_render_compile_native (ordinary texture classes, xr = {0, 0}),
 * reporting the ir3 size and register counts of all three variants. */
static int gfx_consume(void *context, const struct gfx_air_stage *vs,
                       const struct gfx_air_stage *fs)
{
   struct compile_ctx *ctx = context;
   const uint32_t xr[2] = {0, 0};
   const char *error = NULL;
   struct gfx_native *native = piano_render_compile_native(vs, fs, xr, &error);
   if (!native) {
      ctx->failed = true;
      snprintf(ctx->message, sizeof(ctx->message), "%s",
               error ? error : "graphics compile failed");
      return -1;
   }
   const struct ir3_shader_variant *rvs = gfx_vertex(native, 0);
   const struct ir3_shader_variant *bvs = gfx_vertex(native, 1);
   const struct ir3_shader_variant *ps = gfx_fragment(native);
   if (!rvs || !bvs || !ps) {
      gfx_free_native(native);
      ctx->failed = true;
      snprintf(ctx->message, sizeof(ctx->message), "%s",
               "graphics compile produced no variant");
      return -1;
   }
   snprintf(ctx->metrics, sizeof(ctx->metrics),
            "vs=%uB/%d/%d;bin_vs=%uB/%d/%d;fs=%uB/%d/%d",
            rvs->info.size, rvs->info.max_reg, rvs->info.max_half_reg,
            bvs->info.size, bvs->info.max_reg, bvs->info.max_half_reg,
            ps->info.size, ps->info.max_reg, ps->info.max_half_reg);
   gfx_free_native(native);
   return 0;
}

/* Compile one graphics stage against the stub on the opposite side. The
 * front end synthesises the vertex descriptor from the vertex function's
 * stage_in attributes; a failure that names such an attribute is annotated
 * as needing the synthesised descriptor. */
static int compile_pair(struct compile_ctx *ctx, const char *function, uint32_t stage,
                        const uint8_t *vs_bytes, size_t vs_len, const char *vs_entry,
                        const uint8_t *fs_bytes, size_t fs_len, const char *fs_entry)
{
   struct gfx_air_options options = {0};
   options.samples = 1;
   options.color_formats[0] = NEUTRAL_COLOR_FORMAT; /* BGRA8Unorm; no depth */
   char error[2048] = {0};
   if (piano_render_cached_translate_air(vs_bytes, vs_len, fs_bytes, fs_len,
                                          vs_entry, fs_entry, &options, gfx_consume, ctx,
                                          error, sizeof(error))) {
      const char *note = (stage == 1 && (strstr(ctx->failed ? ctx->message : error, "vertex attribute") ||
                                         strstr(ctx->failed ? ctx->message : error, "graphics attribute") ||
                                         strstr(ctx->failed ? ctx->message : error, "attribute location")))
                         ? "needs-vertex-descriptor" : NULL;
      if (ctx->failed) {
         emit(function, stage_name(stage), "FAIL", classify(ctx->message), ctx->message, note);
         return 1;
      }
      emit(function, stage_name(stage), "FAIL", "AIR->SPIR-V", error, note);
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
static void run_function(const char *name, uint32_t stage)
{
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
      switch (stage) {
      case 3: ok = compile_compute(ctx, name, stage, true); break;
      case 1: ok = compile_pair(ctx, name, stage, lib_bytes, lib_len, name,
                                stub_bytes, stub_len, stub_entries[STUB_FRAGMENT]); break;
      case 2: ok = compile_pair(ctx, name, stage, stub_bytes, stub_len,
                                stub_entries[STUB_VERTEX], lib_bytes, lib_len, name); break;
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
      if (now.tv_sec - start.tv_sec > 10 ||
          (now.tv_sec - start.tv_sec == 10 && now.tv_nsec - start.tv_nsec > 0)) {
         kill(pid, SIGKILL);
         waitpid(pid, &status, 0);
         timed_out = 1;
         break;
      }
      usleep(50 * 1000);
   }
   if (timed_out)
      emit(name, stage_name(stage), "FAIL", "timeout", "per-function timeout (10 s)", NULL);
   else if (WIFSIGNALED(status)) {
      char reason[128];
      snprintf(reason, sizeof(reason), "child killed by signal %d (%s)",
               WTERMSIG(status), strsignal(WTERMSIG(status)));
      emit(name, stage_name(stage), "FAIL", "crash", reason, NULL);
   }
   free(ctx);
}

int main(int argc, char **argv)
{
   if (argc != 4) {
      fprintf(stderr, "usage: %s <input.metallib> <out.tsv> <stub.metallib>\n", argv[0]);
      return 2;
   }
   metallib_path = argv[1];
   out = fopen(argv[2], "w");
   if (!out) {
      perror(argv[2]);
      return 1;
   }
   lib_bytes = read_file(argv[1], &lib_len);
   stub_bytes = read_file(argv[3], &stub_len);
   if (!lib_bytes || !stub_bytes) {
      fprintf(stderr, "cannot read input or stub metallib\n");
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
