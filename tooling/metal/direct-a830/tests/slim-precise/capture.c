/* SPDX-License-Identifier: MIT */
/* capture LIBRARY OUTDIR: compile every kernel of a metallib as the engine does (AIR, SPIR-V, NIR, ir3) and
 * keep each kernel's SPIR-V. PIANO_DIRECT_DUMP_ISA names the directory for the final ir3. No device. */
#include "compiler.h"
#include "PianoGpuInputs.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern bool piano_air_functions(const void *, size_t, void *, void (*)(void *, const uint8_t *, size_t, uint32_t));
extern const char *piano_direct_set_compile_label(const char *);

struct kernel { const uint8_t *library; size_t bytes; const char *out; char name[128]; int failed; };

static int consume(void *context, const uint32_t *words, size_t count, const char *entry,
                   const struct piano_direct_air_abi *abi)
{
   struct kernel *k = context;
   char path[1024];
   snprintf(path, sizeof(path), "%s/%s.spv", k->out, k->name);
   FILE *f = fopen(path, "wb");
   if (!f || fwrite(words, 4, count, f) != count || fclose(f))
      return -1;
   struct piano_direct_shader shader = {0};
   const char *error = NULL;
   piano_direct_set_compile_label(k->name);
   if (piano_direct_compile_air_spirv(PIANO_GPU_CHIP_ID, 0, words, count, entry, abi, &shader, &error)) {
      fprintf(stderr, "%s: %s\n", k->name, error ? error : "ir3 compile failed");
      return -1;
   }
   free(shader.binary);
   return 0;
}

static void visit(void *context, const uint8_t *name, size_t length, uint32_t stage)
{
   struct kernel *k = context;
   const uint32_t local[3] = {32, 1, 1};
   char error[2048] = {0};
   if (stage != 3)
      return;
   snprintf(k->name, sizeof(k->name), "%.*s", (int)length, name);
   if (piano_direct_translate_linked_air(k->library, k->bytes, k->name, local, true, NULL, 0, NULL, 0,
                                         piano_direct_compute_capabilities(PIANO_GPU_CHIP_ID), consume, k, error,
                                         sizeof(error))) {
      fprintf(stderr, "%s: %s\n", k->name, error);
      k->failed = 1;
   }
}

int main(int argc, char **argv)
{
   FILE *f = argc == 3 ? fopen(argv[1], "rb") : NULL;
   if (!f)
      return 2;
   fseek(f, 0, SEEK_END);
   struct kernel k = {.bytes = (size_t)ftell(f), .out = argv[2]};
   rewind(f);
   uint8_t *bytes = malloc(k.bytes);
   if (fread(bytes, 1, k.bytes, f) != k.bytes)
      return 2;
   k.library = bytes;
   if (!piano_air_functions(bytes, k.bytes, &k, visit))
      return 2;
   return k.failed;
}
