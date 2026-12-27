/* SPDX-License-Identifier: MIT
 * Compile one kernel of a metallib for one threadgroup size through the engine's own entries
 * (AIR, SPIR-V, NIR, ir3) and leave the ISA dump in PIANO_DIRECT_DUMP_ISA. No device is opened.
 * usage: isa METALLIB FUNCTION THREADS [SPIRV-OUT] */
#include "compiler.h"
#include "PianoGpuInputs.h"
#include <stdio.h>
#include <stdlib.h>

static int consume(void *context, const uint32_t *words, size_t count, const char *entry,
                   const struct piano_direct_air_abi *abi)
{
   const char *path = context, *error = NULL;
   if (path) {
      FILE *file = fopen(path, "wb");
      if (!file || fwrite(words, 4, count, file) != count || fclose(file))
         return -1;
   }
   struct piano_direct_shader shader = {0};
   if (piano_direct_compile_air_spirv(PIANO_GPU_CHIP_ID, 0, words, count, entry, abi, &shader, &error)) {
      fprintf(stderr, "ir3: %s\n", error ? error : "failed");
      return -1;
   }
   printf("lanes=%u shared=%u bytes=%u spirv=%zu\n", shader.subgroup_size, shader.shared_bytes,
          shader.binary_bytes, count);
   free(shader.binary);
   return 0;
}

int main(int argc, char **argv)
{
   if (argc < 4)
      return 2;
   FILE *file = fopen(argv[1], "rb");
   if (!file)
      return 1;
   fseek(file, 0, SEEK_END);
   const size_t bytes = ftell(file);
   rewind(file);
   uint8_t *air = malloc(bytes);
   if (!air || fread(air, 1, bytes, file) != bytes)
      return 1;
   fclose(file);
   const uint32_t local[3] = {(uint32_t)strtoul(argv[3], NULL, 10), 1, 1};
   char error[2048] = {0};
   const int failed = piano_direct_translate_linked_air(
      air, bytes, argv[2], local, true, NULL, 0, NULL, 0,
      piano_direct_compute_capabilities(PIANO_GPU_CHIP_ID), consume, argc > 4 ? argv[4] : NULL,
      error, sizeof(error));
   if (failed)
      fprintf(stderr, "%s: %s\n", argv[2], error);
   free(air);
   return failed ? 1 : 0;
}
