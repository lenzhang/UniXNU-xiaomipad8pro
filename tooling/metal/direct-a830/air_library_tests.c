/* SPDX-License-Identifier: MIT */
/*
 * newLibrary input check for Core Image kernel libraries (metallib header file_type 1:
 * ci_stdlib, ci_filters, ci_raw). The Direct device's newLibraryWithURL/Data path hands the
 * whole metallib to piano_air_functions (DirectMetal.inc); a false return becomes
 * "Invalid Metal library" (nil), CIGaussianBlur then feeds MPSImageGaussianBlur a nil source
 * and iconservicesagent aborts, which wedged WindowServer on pad2 (S45, 12-16). The fix is
 * the lineage patch bridge-0010-core-image-kernel-libraries in build-air.sh.
 *
 * Reads the host's own CoreImage metallibs; exits 77 (meson skip) when none is present.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

bool piano_air_functions(const void *bytes, size_t length, void *context,
                         void (*visit)(void *, const void *, size_t, uint32_t));

static void count(void *context, const void *name, size_t length, uint32_t kind)
{
   (void)name; (void)length; (void)kind;
   ++*(unsigned *)context;
}

static unsigned char *slurp(const char *path, size_t *size)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   long n = ftell(f);
   fseek(f, 0, SEEK_SET);
   unsigned char *bytes = n > 0 ? malloc((size_t)n) : NULL;
   if (bytes && fread(bytes, 1, (size_t)n, f) != (size_t)n) {
      free(bytes);
      bytes = NULL;
   }
   fclose(f);
   *size = bytes ? (size_t)n : 0;
   return bytes;
}

int main(int argc, char **argv)
{
   static const char *dir = "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/";
   static const char *names[] = {"ci_stdlib.metallib", "ci_filters.metallib", "ci_raw.metallib",
                                 "ci_stdlib_stitchable.metallib"};
   int checked = 0, failed = 0, kernel_libraries = 0;
   for (int i = 0; i < (int)(sizeof(names) / sizeof(names[0])); ++i) {
      char path[512];
      snprintf(path, sizeof(path), "%s%s", argc > 1 ? argv[1] : dir, names[i]);
      size_t size;
      unsigned char *bytes = slurp(path, &size);
      if (!bytes || size < 16 || bytes[0] != 'M' || bytes[1] != 'T' || bytes[2] != 'L' || bytes[3] != 'B') {
         printf("absent %s\n", names[i]);
         free(bytes);
         continue;
      }
      unsigned file_type = bytes[10], functions = 0;
      bool ok = piano_air_functions(bytes, size, &functions, count);
      printf("%s %s file_type=%u functions=%u\n", ok ? "ok" : "FAIL", names[i], file_type, functions);
      checked++;
      kernel_libraries += file_type == 1;
      failed += !ok;
      free(bytes);
   }
   if (!checked || !kernel_libraries) {
      printf("SKIP: no Core Image kernel library (file_type 1) on this host\n");
      return 77;
   }
   printf("%d checked, %d Core Image kernel libraries, %d refused\n", checked, kernel_libraries, failed);
   return failed ? 1 : 0;
}
