/* SPDX-License-Identifier: MIT */
#include "compiler.h"
#include "PianoGpuInputs.h"
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
   if (argc != 2)
      return 2;
   FILE *file = fopen(argv[1], "rb");
   if (!file)
      return 1;
   fseek(file, 0, SEEK_END);
   size_t bytes = ftell(file);
   rewind(file);
   uint32_t *words = malloc(bytes);
   if (fread(words, 1, bytes, file) != bytes || bytes % 4)
      return 1;
   fclose(file);
   struct piano_direct_shader shader;
   const char *error;
   if (piano_direct_compile(PIANO_GPU_CHIP_ID, 0, words, bytes / 4, "main", &shader, &error)) {
      fprintf(stderr, "%s\n", error);
      return 1;
   }
   printf("%u bytes, %u lanes, mask %#x, %u constants, %u local, %u driver dwords\n",
          shader.binary_bytes, shader.subgroup_size, shader.bindings, shader.constlen,
          shader.local[0], shader.driver_dwords);
   free(shader.binary);
   free(words);
   return 0;
}
