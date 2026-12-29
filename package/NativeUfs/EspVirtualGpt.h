// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once

// Synthesizes a 4096-byte-sector protective MBR + GPT wrapper around the LUN 0
// EFI System Partition [esp.first, esp.first + esp.blocks) so IOGUIDPartitionScheme
// publishes /dev/diskXs1 with Content C12A7328-F81F-11D2-BA4B-00A0C93EC93B (EFI).
// macOS diskarbitrationd never auto-mounts EFI-typed partitions onto the Desktop,
// while root tools (piano-update / stage_system.py) can mount -o nobrowse privately.

static constexpr uint64_t kEspGptPreBlocks = 6;    // LBA 0 MBR, LBA 1 hdr, LBA 2..5 entries (128 * 128 B)
static constexpr uint64_t kEspGptPostBlocks = 5;   // backup entries (4 blocks) + backup hdr (1 block)
static constexpr size_t kEspGptMetaBlocks = static_cast<size_t>(kEspGptPreBlocks + kEspGptPostBlocks);

static inline void espPut32(uint8_t *dst, uint32_t v)
{
  dst[0] = static_cast<uint8_t>(v);
  dst[1] = static_cast<uint8_t>(v >> 8);
  dst[2] = static_cast<uint8_t>(v >> 16);
  dst[3] = static_cast<uint8_t>(v >> 24);
}

static inline void espPut64(uint8_t *dst, uint64_t v)
{
  espPut32(dst, static_cast<uint32_t>(v));
  espPut32(dst + 4, static_cast<uint32_t>(v >> 32));
}

static inline uint64_t espVirtualTotalBlocks(uint64_t espBlocks)
{
  return espBlocks ? kEspGptPreBlocks + espBlocks + kEspGptPostBlocks : 0;
}

static inline void espVirtualBuildMeta(StoreWindow esp, uint8_t *meta)
{
  memset(meta, 0, kEspGptMetaBlocks * 4096);
  const uint64_t total = espVirtualTotalBlocks(esp.blocks);
  if (!total) return;

  // Block 0: Protective MBR (0xEE covering the 4 KiB-sector disk).
  uint8_t *mbr = meta;
  mbr[446 + 2] = 0x02;
  mbr[446 + 4] = 0xee;
  mbr[446 + 5] = 0xff;
  mbr[446 + 6] = 0xff;
  mbr[446 + 7] = 0xff;
  espPut32(mbr + 446 + 8, 1U);
  const uint64_t mbrSectors = total - 1 > 0xffffffffULL ? 0xffffffffULL : total - 1;
  espPut32(mbr + 446 + 12, static_cast<uint32_t>(mbrSectors));
  mbr[510] = 0x55;
  mbr[511] = 0xaa;

  // Blocks 2..5: 128-entry GPT partition array; entry 0 is EFI System Partition.
  uint8_t *entries = meta + 2 * 4096;
  static constexpr uint8_t kEfiTypeGuid[16] = {
    0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
    0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b
  };
  memcpy(entries, kEfiTypeGuid, 16);
  // Deterministic non-zero partition & disk GUIDs derived from physical window geometry.
  uint8_t partGuid[16] = { 0x50, 0x49, 0x41, 0x4e, 0x4f, 0x45, 0x45, 0x53,
                           0x90, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 };
  espPut32(partGuid + 10, static_cast<uint32_t>(esp.first));
  partGuid[14] = static_cast<uint8_t>(esp.blocks >> 8);
  partGuid[15] = static_cast<uint8_t>(esp.blocks | 1U);
  memcpy(entries + 16, partGuid, 16);
  espPut64(entries + 32, kEspGptPreBlocks);
  espPut64(entries + 40, kEspGptPreBlocks + esp.blocks - 1);
  static constexpr char kPartName[] = "EFI System Partition";
  for (size_t i = 0; kPartName[i]; ++i) {
    entries[56 + 2 * i] = static_cast<uint8_t>(kPartName[i]);
    entries[57 + 2 * i] = 0;
  }
  const uint32_t entriesCrc = rootCrc32(entries, 128 * 128);

  // Copy entries into backup slots (meta blocks 6..9 -> virtual blocks 6 + esp.blocks .. 9 + esp.blocks).
  memcpy(meta + 6 * 4096, entries, 4 * 4096);

  uint8_t diskGuid[16] = { 0x50, 0x49, 0x41, 0x4e, 0x4f, 0x44, 0x44, 0x53,
                           0x90, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02 };
  espPut32(diskGuid + 10, static_cast<uint32_t>(esp.first ^ 0x5a5aa5a5U));

  auto writeHeader = [&](uint8_t *hdr, uint64_t currentLba, uint64_t backupLba, uint64_t entriesLba) {
    memcpy(hdr, "EFI PART", 8);
    espPut32(hdr + 8, 0x00010000U);
    espPut32(hdr + 12, 92U);
    espPut32(hdr + 16, 0U);
    espPut32(hdr + 20, 0U);
    espPut64(hdr + 24, currentLba);
    espPut64(hdr + 32, backupLba);
    espPut64(hdr + 40, kEspGptPreBlocks);
    espPut64(hdr + 48, kEspGptPreBlocks + esp.blocks - 1);
    memcpy(hdr + 56, diskGuid, 16);
    espPut64(hdr + 72, entriesLba);
    espPut32(hdr + 80, 128U);
    espPut32(hdr + 84, 128U);
    espPut32(hdr + 88, entriesCrc);
    espPut32(hdr + 16, rootCrc32(hdr, 92, true));
  };

  writeHeader(meta + 1 * 4096, 1ULL, total - 1, 2ULL);
  writeHeader(meta + 10 * 4096, total - 1, 1ULL, kEspGptPreBlocks + esp.blocks);
}

static inline const uint8_t *espVirtualMetaBlock(StoreWindow esp, const uint8_t *meta, uint64_t vblock)
{
  const uint64_t total = espVirtualTotalBlocks(esp.blocks);
  if (!meta || !total || vblock >= total) return nullptr;
  if (vblock < kEspGptPreBlocks) return meta + vblock * 4096;
  const uint64_t postStart = kEspGptPreBlocks + esp.blocks;
  if (vblock >= postStart) return meta + (kEspGptPreBlocks + (vblock - postStart)) * 4096;
  return nullptr;
}

static inline bool espVirtualWriteAllowed(StoreWindow esp, uint64_t vblock, uint64_t count, uint64_t *physLba)
{
  if (!esp.blocks || !count || vblock < kEspGptPreBlocks || count > esp.blocks ||
      vblock - kEspGptPreBlocks > esp.blocks - count) {
    return false;
  }
  if (physLba) *physLba = esp.first + (vblock - kEspGptPreBlocks);
  return true;
}
