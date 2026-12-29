// SPDX-License-Identifier: BSD-2-Clause-Patent
// Both 4K GPT copies and the exact NativeUfs root discovery path. No device access.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <cstring>
#include "../../NativeUfs/RootDiagnostics.h"

UfsRootDiagnostics gRootDiagnostic;
constexpr int kIOReturnSuccess = 0;
struct SHA256_CTX {};
void SHA256_Init(SHA256_CTX *) { assert(false); }
void SHA256_Update(SHA256_CTX *, const void *, size_t) { assert(false); }
void SHA256_Final(uint8_t *, SHA256_CTX *) { assert(false); }
void rootStage(const char *) {}
static uint8_t disk[64][4096], scratch[4 * 4096];
static int hostRead4k(uint32_t lun, uint64_t first, uint32_t blocks, void *out)
{
  assert(!lun && first + blocks <= 64);
  memcpy(out, disk[first], blocks * 4096);
  return 0;
}
#include "../../NativeUfs/RootLayout.h"

static void put(uint8_t *at, uint32_t value)
{
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(value >> (8 * i));
}

static bool layout(const char *name, bool duplicate, bool damage)
{
  memset(disk, 0, sizeof disk);
  gScratch = scratch;
  constexpr uint8_t esp[] = {0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
                             0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b};
  for (unsigned i = 0; i < (duplicate ? 3u : 2u); ++i) {
    uint8_t *entry = disk[3] + (i+1)*128;
    entry[0] = 1;
    if (!i) memcpy(entry, esp, sizeof esp);
    put(entry + 32, 8+i*16);
    put(entry + 40, 23+i*16);
    const char *label = i ? name : "esp";
    for (unsigned j = 0; label[j]; ++j) entry[56 + 2*j] = label[j];
  }
  memcpy(disk[61], disk[2], 8192);
  for (unsigned i = 0; i < 2; ++i) {
    uint8_t *h = disk[i ? 63 : 1];
    memcpy(h, "EFI PART", 8);
    put(h + 8, 0x10000);
    put(h + 12, 92);
    put(h + 24, i ? 63 : 1);
    put(h + 32, i ? 1 : 63);
    put(h + 40, 4);
    put(h + 48, 60);
    put(h + 72, i ? 61 : 2);
    put(h + 80, 64);
    put(h + 84, 128);
    put(h + 88, rootCrc32(disk[2], 8192));
    put(h + 16, rootCrc32(h, 92, true));
  }
  if (damage) disk[62][0] ^= 1;
  RootLayout found{};
  const char *why = nullptr;
  if (!poolBootArgumentsValid(1, 0, false, name, 0, 2) || !findRootLayout(&found, &why, name, nullptr)) return false;
  const auto part = found.storePart[storePartitionIndex(name)];
  return part.first == 24 && part.blocks == 16 && storeWindowFirst(part, 1, 12) == 27;
}

int main()
{
  for (const char *name : {"macos", "linux_data", "macos_data"}) {
    if (!layout(name, false, false) || layout(name, true, false) || layout(name, false, true)) return 1;
  }
  puts("system-gpt: ok");
}
