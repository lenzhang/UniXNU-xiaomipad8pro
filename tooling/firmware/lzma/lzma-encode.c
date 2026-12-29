// SPDX-License-Identifier: BSD-2-Clause-Patent
// lzma-encode IN OUT: IN as the LZMA stream of a UEFI firmware volume (5 bytes of properties, the length, the data), byte for byte what
// EDK II's LzmaCompress -e writes with its default settings. uefi_recipe.py rebuilds a release's UEFI with it.
#include <stdio.h>
#include <stdlib.h>
#include "LzmaEnc.h"

static void *take(ISzAllocPtr p, size_t size) { (void)p; return malloc(size); }
static void give(ISzAllocPtr p, void *address) { (void)p; free(address); }

int main(int argc, char **argv) {
  if (argc != 3) { fprintf(stderr, "usage: lzma-encode IN OUT\n"); return 2; }
  FILE *in = fopen(argv[1], "rb");
  if (!in || fseek(in, 0, SEEK_END)) { perror(argv[1]); return 1; }
  long end = ftell(in);
  if (end <= 0) { fprintf(stderr, "%s: empty\n", argv[1]); return 1; }
  rewind(in);
  size_t size = (size_t)end, room = size + size / 20 + 65536;
  Byte *plain = malloc(size), *out = malloc(room + 13);
  if (!plain || !out || fread(plain, 1, size, in) != size) { perror(argv[1]); return 1; }
  fclose(in);
  CLzmaEncProps props;
  LzmaEncProps_Init(&props);
  LzmaEncProps_Normalize(&props);
  ISzAlloc memory = { take, give };
  SizeT packed = room, header = 5;
  if (LzmaEncode(out + 13, &packed, plain, size, &props, out, &header, 0, NULL, &memory, &memory) != SZ_OK || header != 5) {
    fprintf(stderr, "lzma-encode: failed\n");
    return 1;
  }
  for (int i = 0; i < 8; i++) out[5 + i] = (Byte)((unsigned long long)size >> (8 * i));
  FILE *result = fopen(argv[2], "wb");
  if (!result || fwrite(out, 1, packed + 13, result) != packed + 13 || fclose(result)) { perror(argv[2]); return 1; }
  return 0;
}
