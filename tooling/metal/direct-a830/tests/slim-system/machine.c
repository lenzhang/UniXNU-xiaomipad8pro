/* SPDX-License-Identifier: MIT
 * Compile compare.metal's and kernels.metal's kernels through the engine's own entries (AIR, SPIR-V, NIR, ir3).
 * Check what the engine is told of each sampler, that its sample compares, that a texture's atomic function is one
 * atomic instruction, and that a kernel with derivatives has them and takes its threads in linear order, whose
 * every four are a quad. No device is opened.
 * usage: machine COMPARE.metallib KERNELS.air */
#include "compiler.h"
#include "PianoGpuInputs.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* sampler_word() of texture.cpp: linear min 1 and mag 2, addresses from 5, 8 and 11 (border 5), border
 * color from 14 (black 1, white 2), comparison from 16 (less or equal 3, greater 4). No mip filter is 0 at 3. */
#define LINEAR (1u << 1 | 1u << 2)
#define BORDER (5u << 5 | 5u << 8 | 5u << 11)

static const struct want {
   const char *kernel;
   uint32_t slot, state;
   bool compares, heap;
   unsigned atomics, derivatives;
} wants[] = {
   {"bound", 0, 0, true, false},
   {"written", UINT32_MAX, LINEAR | 3u << 16, true, false},
   {"bordered", UINT32_MAX, BORDER | 2u << 14 | 4u << 16, true, false},
   {"gathered", UINT32_MAX, LINEAR | 3u << 16, true, false},
   {"argument", UINT32_MAX, 0, true, true},
   {"edge", UINT32_MAX, BORDER | 1u << 14, false, false},
   {"add", .atomics = 1},
   {"least", .atomics = 1},
   {"join", .atomics = 1},
   {"swap", .atomics = 1},
   {"slope", .derivatives = 2},
};

static int consume(void *context, const uint32_t *words, size_t count, const char *entry,
                   const struct piano_direct_air_abi *abi)
{
   const struct want *want = context;
   unsigned samplers = 0;
   for (uint32_t i = 0; i < abi->descriptor_count; ++i) {
      const struct piano_direct_descriptor *d = &abi->descriptors[i];
      if (!(d->flags & PIANO_DIRECT_TEX_SAMPLER))
         continue;
      ++samplers;
      if (d->sampler_slot != want->slot || d->sampler_state != want->state ||
          !!(d->flags & PIANO_DIRECT_TEX_HEAP) != want->heap) {
         fprintf(stderr, "%s: sampler slot %u state %#x flags %#x\n", want->kernel, d->sampler_slot,
                 d->sampler_state, d->flags);
         return -1;
      }
   }
   if (samplers != !(want->atomics || want->derivatives)) {
      fprintf(stderr, "%s: %u samplers\n", want->kernel, samplers);
      return -1;
   }
   const char *error = NULL;
   struct piano_direct_shader shader = {0};
   if (piano_direct_compile_air_spirv(PIANO_GPU_CHIP_ID, 0, words, count, entry, abi, &shader, &error)) {
      fprintf(stderr, "%s: ir3: %s\n", want->kernel, error ? error : "failed");
      return -1;
   }
   free(shader.binary);
   if (want->derivatives && !shader.linear_dispatch) {
      fprintf(stderr, "%s: threads in no linear order\n", want->kernel);
      return -1;
   }
   return 0;
}

/* What the dump in `directory` holds; the dump is removed. */
struct counts {
   unsigned samples, compared, atomics, derivatives;
};

static struct counts count(const char *directory)
{
   struct counts n = {0};
   DIR *files = opendir(directory);
   for (struct dirent *entry; files && (entry = readdir(files));) {
      char path[1024], line[1024];
      if (entry->d_name[0] == '.')
         continue;
      snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
      FILE *file = strstr(entry->d_name, ".isa") ? fopen(path, "r") : NULL;
      while (file && fgets(line, sizeof(line), file)) {
         n.atomics += strstr(line, "atomic.b.") != NULL;
         n.derivatives += strstr(line, "dsx") || strstr(line, "dsy");
         /* Not isam, which takes no sampler, nor a sample into r63, which only fills the cache. */
         const char *op = strstr(line, "sam.");
         op = op && (op == line || op[-1] != 'i') ? op : strstr(line, "saml.");
         op = op ? op : strstr(line, "gather4");
         const char *end = op ? strchr(op, ' ') : NULL;
         if (!end || strstr(line, ")r63.x"))
            continue;
         ++n.samples;
         for (const char *s = op; (s = strstr(s, ".s")) && s < end; ++s)
            n.compared += s[2] == '.' || s[2] == ' ';
      }
      if (file)
         fclose(file);
      unlink(path);
   }
   if (files)
      closedir(files);
   return n;
}

static uint8_t *contents(const char *path, size_t *bytes)
{
   FILE *file = fopen(path, "rb");
   if (!file)
      return NULL;
   fseek(file, 0, SEEK_END);
   *bytes = ftell(file);
   rewind(file);
   uint8_t *data = malloc(*bytes);
   if (data && fread(data, 1, *bytes, file) != *bytes) {
      free(data);
      data = NULL;
   }
   fclose(file);
   return data;
}

int main(int argc, char **argv)
{
   uint8_t *air[2] = {0};
   size_t bytes[2] = {0};
   for (unsigned i = 0; i < 2; ++i) {
      if (argc != 3 || !(air[i] = contents(argv[1 + i], &bytes[i])))
         return 2;
   }
   char directory[] = "/tmp/slim-machine-XXXXXX";
   if (!mkdtemp(directory))
      return 2;
   setenv("PIANO_DIRECT_DUMP_ISA", directory, 1);
   unsigned failures = 0;
   for (unsigned i = 0; i < sizeof(wants) / sizeof(*wants); ++i) {
      const struct want *want = &wants[i];
      const uint32_t local[3] = {32, 1, 1};
      const unsigned from = want->atomics || want->derivatives;
      char error[2048] = {0};
      const int failed = piano_direct_translate_linked_air(
         air[from], bytes[from], want->kernel, local, true, NULL, 0, NULL, 0,
         piano_direct_compute_capabilities(PIANO_GPU_CHIP_ID), consume, (void *)want, error, sizeof(error));
      const struct counts n = count(directory);
      const bool ok = !failed && n.atomics == want->atomics && (from ? !n.samples : n.samples) &&
                      n.derivatives == want->derivatives &&
                      n.compared == (want->compares ? n.samples : 0);
      printf("%s %s: %u of %u samples compare, %u image atomics, %u derivatives %s\n", ok ? "ok" : "FAIL",
             want->kernel, n.compared, n.samples, n.atomics, n.derivatives, error);
      failures += !ok;
   }
   rmdir(directory);
   free(air[0]);
   free(air[1]);
   return failures ? 1 : 0;
}
