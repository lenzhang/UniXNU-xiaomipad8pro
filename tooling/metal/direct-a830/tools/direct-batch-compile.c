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
 * metrics: one group per variant, "vs:", "bin:", "fs:" or "cs:", with the
 * FNV-1a-style hash of the binary and the ir3 statistics.
 *
 * The table accounts for every function in the container's own directory. A
 * container that cannot be read, that names no function, or whose directory
 * names a stage the front end does not list is an error: a "(file)" or
 * "AIR-list" FAIL row and exit status 3. (Until 12-26 a refused container was
 * a SKIP row and status 0, and QuartzCore, a universal file, was never
 * compiled.) Of a universal file the newest AIR slice is compiled.
 */
#include "compiler.h"
#include "gfx/DirectGraphicsCompiler.h"
#include "PianoGpuInputs.h"
#include "ir3/ir3_shader.h"

#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>

extern bool piano_air_functions(const void *bytes, size_t length, void *context,
                                void (*visit)(void *, const uint8_t *, size_t, uint32_t));
extern bool piano_air_constant_indices_typed(const void *bytes, size_t length, const char *entry,
                                             void *context,
                                             void (*visit)(void *, uint32_t, uint32_t, size_t));

static FILE *out;
static const char *metallib_path;
static uint8_t *lib_bytes;
static size_t lib_len;
static unsigned shard, shards = 1; /* SHARD=i/n: compile every n-th function, from the i-th. */
static char dump_directory[256];

/* An option set: the function constants of one real pipeline. */
struct option_set {
   char *function, *name;
   struct piano_direct_function_constant constants[64];
   uint8_t values[64][16];
   size_t count;
   struct option_set *next;
};
static struct option_set *option_sets;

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
   case 6: return "intersection";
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
   const char *row; /* the function column of its line */
   enum gfx_stage graphics_stage;
   struct piano_direct_function_constant *constants;
   size_t constant_count, constant_capacity;
   bool constant_error;
   bool failed;
   char message[2048];
   char metrics[1024];
};

static uint64_t fnv1a(const void *bytes, size_t length)
{
   const uint8_t *p = bytes;
   uint64_t hash = 1469598103934665603ull; /* The basis of every corpus table kept so far. */
   for (size_t i = 0; i < length; ++i)
      hash = (hash ^ p[i]) * 1099511628211ull;
   return hash;
}

static void variant_metrics(char *text, size_t capacity, const char *tag,
                            const struct ir3_shader_variant *v)
{
   const size_t used = strlen(text);
   const struct ir3_info *info = &v->info;
   snprintf(text + used, capacity - used,
            "%s%s:hash=%016" PRIx64 ",instrs=%u,nops=%u,ss=%u,sy=%u,sstall=%u,systall=%u"
            ",full=%d,half=%d,loops=%u,waves=%d,constlen=%u,preamble=%u,early=%u,stp=%u"
            ",ldp=%u,dwords=%u,pvt=%u,cat1=%u,cat2=%u,cat3=%u,cat4=%u,cat5=%u,cat6=%u",
            used ? ";" : "", tag, v->bin ? fnv1a(v->bin, info->size) : 0, info->instrs_count,
            info->nops_count, info->ss, info->sy, info->sstall, info->systall, info->max_reg + 1,
            info->max_half_reg + 1, v->loops, info->max_waves, v->constlen,
            info->preamble_instrs_count, v->early_preamble ? 1u : 0u, info->stp_count,
            info->ldp_count, info->sizedwords, v->pvtmem_size, info->instrs_per_cat[1],
            info->instrs_per_cat[2], info->instrs_per_cat[3], info->instrs_per_cat[4],
            info->instrs_per_cat[5], info->instrs_per_cat[6]);
}

/* Empty the dump directory after each function. One file per scan: a directory that changes
 * while it is read may skip an entry, and a file left behind would give the next kernel the
 * statistics of this one. */
static void empty_dump_directory(void)
{
   for (bool found = true; found;) {
      char path[600];
      DIR *directory = opendir(dump_directory);
      found = false;
      for (struct dirent *entry; directory && !found && (entry = readdir(directory));) {
         if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) {
            snprintf(path, sizeof(path), "%s/%s", dump_directory, entry->d_name);
            found = true;
         }
      }
      if (directory)
         closedir(directory);
      if (found && unlink(path)) {
         perror(path);
         exit(1);
      }
   }
}

/* A compute variant does not leave the engine; its statistics are read from the
 * file PIANO_DIRECT_DUMP_ISA makes it write. */
static void compute_metrics(char *text, size_t capacity, const void *binary, size_t bytes)
{
   static const char *const keys[][2] = {
      {"instrs", "instrs"}, {"nops", "nops"}, {"ss", "ss"}, {"sy", "sy"}, {"sstall", "sstall"},
      {"systall", "systall"}, {"full_regs", "full"}, {"half_regs", "half"}, {"loops", "loops"},
      {"max_waves", "waves"}, {"constlen", "constlen"}, {"preamble_instrs", "preamble"},
      {"early_preamble", "early"}, {"stp", "stp"}, {"ldp", "ldp"}, {"sizedwords", "dwords"},
      {"pvtmem_bytes", "pvt"}, {"cat1", "cat1"}, {"cat2", "cat2"}, {"cat3", "cat3"},
      {"cat4", "cat4"}, {"cat5", "cat5"}, {"cat6", "cat6"}};
   static char dump[16384];
   DIR *directory = opendir(dump_directory);
   text[0] = 0;
   if (!directory)
      return;
   for (struct dirent *entry; (entry = readdir(directory));) {
      char path[600];
      if (entry->d_name[0] == '.')
         continue;
      snprintf(path, sizeof(path), "%s/%s", dump_directory, entry->d_name);
      const int file = open(path, O_RDONLY);
      const ssize_t length = file >= 0 ? read(file, dump, sizeof(dump) - 1) : 0;
      if (file >= 0)
         close(file);
      if (length <= 0)
         continue;
      dump[length] = 0;
      if (strncmp(dump, "key=", 4))
         continue;
      size_t used = snprintf(text, capacity, "cs:hash=%016" PRIx64, fnv1a(binary, bytes));
      for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); ++i) {
         char key[64];
         snprintf(key, sizeof(key), "\n%s=", keys[i][0]);
         const char *value = strstr(dump, key);
         used += snprintf(text + used, capacity - used, ",%s=%lu", keys[i][1],
                          value ? strtoul(value + strlen(key), NULL, 10) : 0xfffffffful);
      }
   }
   closedir(directory);
}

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
   compute_metrics(ctx->metrics, sizeof(ctx->metrics), shader.binary, shader.binary_bytes);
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
         emit(ctx->row, stage_name(stage), "FAIL", classify(ctx->message), ctx->message, NULL);
         return 1;
      }
      emit(ctx->row, stage_name(stage), "FAIL", "AIR->SPIR-V", error, NULL);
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
      variant_metrics(ctx->metrics, sizeof(ctx->metrics), "vs", vs);
      if (bin && bin != vs)
         variant_metrics(ctx->metrics, sizeof(ctx->metrics), "bin", bin);
   } else {
      const struct ir3_shader_variant *fs = gfx_fragment(native);
      variant_metrics(ctx->metrics, sizeof(ctx->metrics), "fs", fs);
   }
   gfx_free_native(native);
   return 0;
}

struct undefined_constant {
   struct compile_ctx *ctx;
   uint32_t index;
   bool found;
};

static void define_as_zero(void *context, uint32_t index, uint32_t type, size_t size)
{
   struct undefined_constant *undefined = context;
   if (index == undefined->index && !undefined->found) {
      undefined->found = true;
      collect_zero_constant(undefined->ctx, index, type, size);
   }
}

static int compile_graphics(struct compile_ctx *ctx, const char *function, uint32_t stage)
{
   ctx->graphics_stage = stage == 1 ? GFX_VERTEX : GFX_FRAGMENT;
   char error[2048] = {0};
   int status;
   /* A constant that an option set leaves undefined and the shader reads is zero, as in the
    * render path (GraphicsSpecialization.rs). The kernel entry does that itself. */
   for (struct undefined_constant undefined = {ctx};; undefined.found = false) {
      status = gfx_translate_stage_air(lib_bytes, lib_len, function, ctx->graphics_stage,
                                       ctx->constants, ctx->constant_count,
                                       gfx_consume, ctx, error, sizeof(error));
      if (!status || ctx->failed ||
          sscanf(error, "needs pipeline input: FunctionConstant { index: %u", &undefined.index) != 1 ||
          !piano_air_constant_indices_typed(lib_bytes, lib_len, function, &undefined, define_as_zero) ||
          !undefined.found || ctx->constant_error)
         break;
   }
   if (status) {
      const char *message = ctx->failed ? ctx->message : error;
      const char *note = stage == 1 && (strstr(message, "vertex attribute") ||
                                       strstr(message, "graphics attribute") ||
                                       strstr(message, "attribute location"))
                         ? "needs-vertex-descriptor" : NULL;
      emit(ctx->row, stage_name(stage), "FAIL", ctx->failed ? classify(message) : "AIR->SPIR-V",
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

/* `options`: the constants of this row; NULL: typed zeros. */
static void run_function(const char *function, uint32_t stage, const struct option_set *options)
{
   char name[600];
   snprintf(name, sizeof(name), "%s%s%s", function, options ? "#" : "",
            options ? options->name : "");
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
      alarm((unsigned)batch_timeout_s());
      setenv("PIANO_DIRECT_DUMP_ISA", dump_directory, 1);
      ctx->row = name;
      if (options) {
         ctx->constant_count = ctx->constant_capacity = options->count;
         ctx->constants = malloc((options->count + 1) * sizeof(*ctx->constants));
         if (!ctx->constants)
            _exit(1);
         memcpy(ctx->constants, options->constants, options->count * sizeof(*ctx->constants));
      } else if (!piano_air_constant_indices_typed(lib_bytes, lib_len, function, ctx,
                                                   collect_zero_constant) ||
                 ctx->constant_error) {
         emit(name, stage_name(stage), "FAIL", "driver", "could not collect function constants", NULL);
         _exit(1);
      }
      switch (stage) {
      case 3: ok = compile_compute(ctx, function, stage, true); break;
      case 1:
      case 2: ok = compile_graphics(ctx, function, stage); break;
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
   while (waitpid(pid, &status, 0) < 0) {
   }
   empty_dump_directory();
   timed_out = WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM;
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

static uint32_t big32(const uint8_t *p)
{
   return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint64_t little(const uint8_t *p, unsigned bytes)
{
   uint64_t value = 0;
   while (bytes--)
      value = value << 8 | p[bytes];
   return value;
}

/* Narrow lib_bytes to the newest AIR slice of a universal file: Apple's hold one
 * per AIR version beside the GPU binaries. False: no such slice. */
static bool select_air_slice(void)
{
   if (lib_len < 8 || (big32(lib_bytes) & ~1u) != 0xcafebabe) /* fat_header, fat_header_64 */
      return true;
   const bool wide = big32(lib_bytes) & 1;
   const size_t record = wide ? 32 : 20;
   const uint32_t count = big32(lib_bytes + 4);
   size_t best_offset = 0, best_length = 0;
   uint32_t best_version = 0;
   for (uint32_t i = 0; i < count && 8 + (i + 1) * record <= lib_len; ++i) {
      const uint8_t *arch = lib_bytes + 8 + i * record;
      const uint64_t offset = wide ? (uint64_t)big32(arch + 8) << 32 | big32(arch + 12) : big32(arch + 8);
      const uint64_t length = wide ? (uint64_t)big32(arch + 16) << 32 | big32(arch + 20) : big32(arch + 12);
      const uint32_t version = big32(arch + 4) & 0xffffff;
      if (big32(arch) != 0x01000017 /* CPU_TYPE_AIR64 */ || offset > lib_len ||
          length > lib_len - offset || (best_length && version <= best_version))
         continue;
      best_offset = offset;
      best_length = length;
      best_version = version;
   }
   lib_bytes += best_offset;
   lib_len = best_length;
   return best_length != 0;
}

/* The container's own list of functions, read without the AIR front end. The
 * type is Metal's: 0 vertex, 1 fragment, 2 kernel, 3 unqualified, 4 visible,
 * 5 extern, 6 intersection, 7 mesh, 8 object. */
static bool read_directory(struct func_list *list)
{
   if (lib_len < 88)
      return false;
   const uint64_t offset = little(lib_bytes + 24, 8), length = little(lib_bytes + 32, 8);
   if (offset > lib_len - 4 || length > lib_len - 4 - offset)
      return false;
   const uint8_t *at = lib_bytes + offset + 4, *const end = at + length;
   for (uint64_t count = little(lib_bytes + offset, 4); count; --count) {
      if (end - at < 8)
         return false;
      const uint64_t bytes = little(at, 4);
      if (bytes < 8 || bytes > (uint64_t)(end - at))
         return false;
      const uint8_t *tag = at + 4, *const limit = at + bytes;
      const uint8_t *name = NULL;
      size_t name_length = 0;
      uint32_t type = UINT32_MAX;
      while (limit - tag >= 6 && memcmp(tag, "ENDT", 4)) {
         const size_t size = little(tag + 4, 2);
         if (size > (size_t)(limit - tag) - 6)
            return false;
         if (!memcmp(tag, "NAME", 4)) {
            name = tag + 6;
            name_length = strnlen((const char *)name, size);
         } else if (!memcmp(tag, "TYPE", 4) && size == 1) {
            type = tag[6];
         }
         tag += 6 + size;
      }
      if (!name || type == UINT32_MAX)
         return false;
      visit_collect(list, name, name_length, type);
      at = limit;
   }
   return true;
}

/* A row for every directory entry the front end did not list. False if one of
 * them is a stage it has to list. */
static bool account_for_directory(const struct func_list *directory, const struct func_list *listed)
{
   static const char *const types[] = {"vertex", "fragment", "kernel", "unqualified", "visible",
                                       "extern", "intersection", "mesh", "object"};
   bool complete = true;
   for (size_t i = 0; i < directory->count; ++i) {
      const uint32_t type = directory->stages[i];
      size_t j = 0;
      while (j < listed->count && strcmp(directory->names[i], listed->names[j]))
         ++j;
      if (j < listed->count)
         continue;
      const bool no_entry = type == 3 || type == 5 || type == 7 || type == 8;
      complete &= no_entry;
      if (!shard)
         emit(directory->names[i], type < 9 ? types[type] : "other", no_entry ? "SKIP" : "FAIL",
              no_entry ? "stage" : "AIR-list",
              no_entry ? "not a stage the front end lists"
                       : "in the container's directory but not listed by the AIR front end", NULL);
   }
   return complete;
}

/* PIANO_BATCH_CONSTANTS: a file of option sets. The run then compiles only the
 * functions it names, once per set, as "function#set". One set per line:
 *   function <tab> set <tab> constant:MTLDataType:hex bytes[,...]
 * where constant is a name or an index.
 * '#' starts a comment line. Constants a set does not name stay undefined, as
 * they do in the app. */
static bool read_option_sets(const char *path)
{
   FILE *file = fopen(path, "r");
   if (!file)
      return false;
   struct option_set **tail = &option_sets;
   static char line[8192];
   while (fgets(line, sizeof(line), file)) {
      line[strcspn(line, "\n")] = 0;
      if (!*line || *line == '#')
         continue;
      char *cursor = line, *function = strsep(&cursor, "\t"), *set_name = strsep(&cursor, "\t");
      struct option_set *set = calloc(1, sizeof(*set));
      if (!set || !set_name || !cursor)
         return false;
      set->function = strdup(function);
      set->name = strdup(set_name);
      while (cursor && *cursor) {
         char *item = strsep(&cursor, ","), *name = strsep(&item, ":"), *end;
         if (!item)
            return false;
         const uint32_t type = strtoul(item, &end, 10);
         const uint32_t index = strtoul(name, NULL, 10);
         const bool named = *name < '0' || *name > '9';
         if (set->count == 64 || *end != ':')
            return false;
         uint8_t *value = set->values[set->count];
         size_t length = 0;
         for (const char *hex = end + 1; *hex; hex += 2) {
            unsigned byte;
            if (length == 16 || !hex[1] || sscanf(hex, "%2x", &byte) != 1)
               return false;
            value[length++] = (uint8_t)byte;
         }
         set->constants[set->count++] = (struct piano_direct_function_constant){
            .index = named ? 0 : index, .metal_data_type = type, .bytes = value, .length = length,
            .name = named ? strdup(name) : NULL, .name_length = named ? strlen(name) : 0};
      }
      *tail = set;
      tail = &set->next;
   }
   fclose(file);
   return option_sets != NULL;
}

enum { EXIT_INCOMPLETE = 3 };

static int refuse(const char *layer, const char *reason)
{
   if (!shard)
      emit("(file)", "-", "FAIL", layer, reason, NULL);
   fprintf(stderr, "%s: %s\n", metallib_path, reason);
   return EXIT_INCOMPLETE;
}

int main(int argc, char **argv)
{
   if (argc != 3) {
      fprintf(stderr, "usage: [SHARD=i/n] [PIANO_BATCH_CONSTANTS=FILE] %s <input.metallib> <out.tsv>\n",
              argv[0]);
      return 2;
   }
   metallib_path = argv[1];
   const char *share = getenv("SHARD"), *constants = getenv("PIANO_BATCH_CONSTANTS");
   if (share && (sscanf(share, "%u/%u", &shard, &shards) != 2 || shard >= shards)) {
      fprintf(stderr, "SHARD is i/n with i below n\n");
      return 2;
   }
   if (constants && !read_option_sets(constants)) {
      fprintf(stderr, "cannot read option sets: %s\n", constants);
      return 2;
   }
   out = fopen(argv[2], "w");
   if (!out) {
      perror(argv[2]);
      return 1;
   }
   fputs("metallib\tfunction\tstage\tresult\tlayer\terror\tmetrics\n", out);
   lib_bytes = read_file(argv[1], &lib_len);
   if (!lib_bytes)
      return refuse("AIR-load", "cannot read the file");
   if (!select_air_slice())
      return refuse("AIR-load", "universal file without an AIR slice (GPU binaries only)");
   struct func_list list = {0}, directory = {0};
   const bool container = lib_len >= 4 && !memcmp(lib_bytes, "MTLB", 4);
   if (container && !read_directory(&directory))
      return refuse("AIR-load", "the container's function directory cannot be read");
   if (container && !directory.count)
      return refuse("AIR-load", "the container names no function");
   if (!piano_air_functions(lib_bytes, lib_len, &list, visit_collect))
      return refuse("AIR-load", "the AIR front end refused the container");
   if (!list.count && !directory.count)
      return refuse("AIR-load", "the library names no function");
   const char *temporary = getenv("TMPDIR");
   snprintf(dump_directory, sizeof(dump_directory), "%s/corpus-%d",
            temporary && *temporary ? temporary : "/tmp", (int)getpid());
   if (mkdir(dump_directory, 0700)) {
      perror(dump_directory);
      return 1;
   }
   bool complete = true;
   size_t row = 0;
   if (constants) {
      for (struct option_set *set = option_sets; set; set = set->next) {
         size_t i = 0;
         while (i < list.count && strcmp(list.names[i], set->function))
            ++i;
         if (i == list.count) {
            complete = false;
            if (!shard)
               emit(set->function, "-", "FAIL", "AIR-list", "an option set names no function here", NULL);
         } else if (row++ % shards == shard) {
            run_function(list.names[i], list.stages[i], set);
         }
      }
   } else {
      for (size_t i = 0; i < list.count; ++i)
         if (batch_selected(list.names[i]) && row++ % shards == shard)
            run_function(list.names[i], list.stages[i], NULL);
      if (container && !getenv("PIANO_BATCH_ONLY"))
         complete = account_for_directory(&directory, &list);
   }
   rmdir(dump_directory);
   if (!shard)
      fprintf(stderr, "%s: enumerated %zu functions\n", metallib_path, list.count);
   return complete ? 0 : EXIT_INCOMPLETE;
}
