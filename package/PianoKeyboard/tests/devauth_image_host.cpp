// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of ../DevauthImage.h over a FAT16 volume built here, with a made-up ELF (nothing of the vendor's file). Run by
// run-devauth-host.py.
extern "C" {
#include "DevauthImage.h"
}
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)
using Bytes = std::vector<uint8_t>;

static void put(Bytes &b, size_t at, uint64_t v, unsigned n) { for (unsigned i = 0; i < n; ++i) b[at + i] = uint8_t(v >> (8 * i)); }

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

struct Segment { uint32_t type, offset, size; };
// The parts of a split image: headers (segment 0), the hash segment (1), two loadable ones and one that is not loaded.
static const Segment kSegments[] = {{0, 0, 52 + 5 * 32}, {0, 0x1000, 700}, {1, 0x2000, 5000}, {1, 0x4000, 33}, {4, 0x4800, 100}};
static Bytes elf()
{
  Bytes e(0x4800 + 100);
  for (size_t i = 0; i < e.size(); ++i) e[i] = uint8_t(i * 31 + i / 256);
  std::fill(e.begin(), e.begin() + 0x400, 0);
  memcpy(e.data(), "\177ELF\1\1\1", 7);
  put(e, 16, 2, 2); put(e, 18, 40, 2); put(e, 20, 1, 4); put(e, 28, 52, 4); put(e, 40, 52, 2); put(e, 42, 32, 2); put(e, 44, 5, 2);
  for (unsigned i = 0; i < 5; ++i) {
    put(e, 52 + 32 * i, kSegments[i].type, 4);
    put(e, 52 + 32 * i + 4, kSegments[i].offset, 4);
    put(e, 52 + 32 * i + 16, kSegments[i].size, 4);
    put(e, 52 + 32 * i + 20, kSegments[i].size, 4);
    if (i == 0) put(e, 52 + 32 * i + 24, 7u << 24, 4);
    if (i == 1) put(e, 52 + 32 * i + 24, 2u << 24, 4);
  }
  return e;
}
static Bytes part(const Bytes &e, unsigned i) { return Bytes(e.begin() + kSegments[i].offset, e.begin() + kSegments[i].offset + kSegments[i].size); }
static std::map<std::string, Bytes> split(const Bytes &e)
{
  Bytes mdt = part(e, 0);
  const Bytes hash = part(e, 1);
  mdt.insert(mdt.end(), hash.begin(), hash.end());   // as the vendor's tool writes it: the headers, then the hash segment
  return {{"DEVAUTH MDT", mdt}, {"DEVAUTH B00", part(e, 0)}, {"DEVAUTH B01", hash}, {"DEVAUTH B02", part(e, 2)},
          {"DEVAUTH B03", part(e, 3)}, {"DEVAUTH B04", part(e, 4)}, {"OTHER   B02", Bytes(9)}};
}

static int open(Volume &v, piano_devauth_image &image, uint32_t limit = 1u << 20)
{
  static FatVolume fat;
  static uint8_t scratch[4096];
  if (fat_mount(&fat, v.disk.size(), Volume::read, &v)) return 1;
  return piano_devauth_image_open(&image, &fat, scratch, sizeof scratch, limit);
}

int main()
{
  const Bytes e = elf();
  Bytes want = e;   // joined: the gaps between the segments read as zeros
  std::fill(want.begin(), want.end(), 0);
  for (const auto &s : kSegments) std::copy(e.begin() + s.offset, e.begin() + s.offset + s.size, want.begin() + s.offset);
  piano_devauth_image image;
  for (const char *headers : {"DEVAUTH MDT", "DEVAUTH B00"}) {
    auto files = split(e);
    files.erase(std::string(headers) == "DEVAUTH MDT" ? "DEVAUTH B00" : "DEVAUTH MDT");
    Volume v(files);
    CHECK(open(v, image) == DevauthImageOk && image.bytes == e.size());
    Bytes got(image.bytes + 1, 0xee);
    CHECK(piano_devauth_image_read(&image, got.data()) == DevauthImageOk && got.back() == 0xee);
    got.pop_back();
    CHECK(got == want);
  }
  {  // a segment that is not loaded may be missing: zeros; a loadable one may not
    auto files = split(e);
    files.erase("DEVAUTH B04");
    Volume v(files);
    CHECK(open(v, image) == DevauthImageOk && image.bytes == e.size());
    Bytes got(image.bytes);
    CHECK(piano_devauth_image_read(&image, got.data()) == DevauthImageOk && !got[0x4800] && !got.back() && got[0x4000] == e[0x4000]);
    files.erase("DEVAUTH B03");
    Volume w(files);
    CHECK(open(w, image) == DevauthImageMissing);
  }
  {  // sizes that do not agree with the headers, the limit, no headers
    auto files = split(e);
    files["DEVAUTH B02"].pop_back();
    Volume v(files);
    CHECK(open(v, image) == DevauthImageFormat);
    Volume whole(split(e));
    CHECK(open(whole, image, uint32_t(e.size()) - 1) == DevauthImageTooBig);
    CHECK(open(whole, image, uint32_t(e.size())) == DevauthImageOk);
    files = split(e);
    files["DEVAUTH MDT"][0] = 0;
    Volume bad(files);
    CHECK(open(bad, image) == DevauthImageFormat);
    files["DEVAUTH MDT"] = Bytes(40, 1);
    Volume tiny(files);
    CHECK(open(tiny, image) == DevauthImageFormat);
  }
  {  // joined already
    Volume v({{"DEVAUTH MBN", e}});
    CHECK(open(v, image) == DevauthImageOk && image.bytes == e.size());
    Bytes got(image.bytes);
    CHECK(piano_devauth_image_read(&image, got.data()) == DevauthImageOk && got == e);
    CHECK(open(v, image, 100) == DevauthImageTooBig);
  }
  {
    Volume v({{"KEYMINT MBN", e}});
    CHECK(open(v, image) == DevauthImageMissing);
    CHECK(piano_devauth_image_read(&image, nullptr) == DevauthImageFormat);
  }
  {  // a disk that stops answering
    Volume v(split(e));
    CHECK(open(v, image) == DevauthImageOk);
    v.failAt = Volume::at(image.piece[2].first_cluster) + 100;
    Bytes got(image.bytes);
    CHECK(piano_devauth_image_read(&image, got.data()) == DevauthImageRead);
    v.failAt = Volume::at(2 + 0);
    piano_devauth_image other;
    int rc = open(v, other);
    CHECK(rc != DevauthImageTooBig);
  }
  printf("%s: devauth image from a FAT volume: %u checks\n", failures ? "FAIL" : "PASS", checks);
  return failures != 0;
}
