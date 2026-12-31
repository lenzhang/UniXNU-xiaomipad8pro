// SPDX-License-Identifier: BSD-2-Clause-Patent
// A FAT16 volume with an IMAGE directory, built in memory for the devauth host tests.
#ifndef DEVAUTH_VOLUME_H
#define DEVAUTH_VOLUME_H
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using Bytes = std::vector<uint8_t>;

inline void put(Bytes &b, size_t at, uint64_t v, unsigned n) { for (unsigned i = 0; i < n; ++i) b[at + i] = uint8_t(v >> (8 * i)); }

// 512-byte sectors and clusters, 2 FATs, 512 root entries: enough clusters to be FAT16.
struct Volume {
  static constexpr unsigned kClusters = 8000, kFat = 32, kReserved = 1, kRoot = 32, kData = kReserved + 2 * kFat + kRoot;
  Bytes disk = Bytes((kData + kClusters) * 512);
  unsigned next = 2;
  uint64_t failAt = ~0ull;   // a read that touches this byte fails

  unsigned store(const Bytes &data)
  {
    const unsigned n = unsigned((data.size() + 511) / 512), first = next;
    for (unsigned i = 0; i < n; ++i, ++next) {
      const uint16_t link = i + 1 == n ? 0xffff : uint16_t(next + 1);
      for (unsigned f = 0; f < 2; ++f) put(disk, (kReserved + f * kFat) * 512 + next * 2, link, 2);
      memcpy(&disk[at(next)], &data[i * 512], data.size() - i * 512 < 512 ? data.size() - i * 512 : 512);
    }
    return n ? first : 0;
  }
  static size_t at(unsigned cluster) { return (kData + cluster - 2) * 512u; }
  static void entry(Bytes &dir, size_t i, const char *name83, uint8_t attributes, unsigned first, uint32_t size)
  {
    memcpy(&dir[i * 32], name83, 11);
    dir[i * 32 + 11] = attributes;
    put(dir, i * 32 + 26, first, 2);
    put(dir, i * 32 + 28, size, 4);
  }
  explicit Volume(const std::map<std::string, Bytes> &files)
  {
    disk[0] = 0xeb; disk[1] = 0x3c; disk[2] = 0x90;
    memcpy(&disk[3], "TESTFAT ", 8);
    put(disk, 11, 512, 2); disk[13] = 1; put(disk, 14, kReserved, 2); disk[16] = 2; put(disk, 17, 512, 2);
    put(disk, 19, kData + kClusters, 2); disk[21] = 0xf8; put(disk, 22, kFat, 2);
    disk[510] = 0x55; disk[511] = 0xaa;
    Bytes dir(512 * 4);
    size_t i = 0;
    for (const auto &f : files) entry(dir, i++, f.first.c_str(), 0x20, store(f.second), uint32_t(f.second.size()));
    Bytes root(kRoot * 512);
    entry(root, 0, "IMAGE      ", 0x10, store(dir), 0);
    memcpy(&disk[(kReserved + 2 * kFat) * 512], root.data(), root.size());
  }
  static int read(void *context, uint64_t offset, void *to, size_t length)
  {
    auto *v = static_cast<Volume *>(context);
    if (offset > v->disk.size() || length > v->disk.size() - offset) return -1;
    if (v->failAt >= offset && v->failAt - offset < length) return -1;
    memcpy(to, &v->disk[offset], length);
    return 0;
  }
};
#endif
