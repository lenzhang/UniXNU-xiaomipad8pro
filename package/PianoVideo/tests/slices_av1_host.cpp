// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Synthetic Main sequence headers. The bit writer is shared with the HEVC fixtures.
#include "PianoVideoVTContract.h"
#include "HEVCFixture.h"
#include <cstdio>

using namespace pianovideo;
using hevcfixture::Bytes;
using vtwire::cc;

static Bytes record(unsigned level, bool reduced, bool high) {
  hevcfixture::Writer w;
  w.put(0, 3); w.put(reduced, 1); w.put(reduced, 1);
  if (!reduced) w.put(0, 19); // no timing or display delay, one operating point, idc 0
  w.put(level, 5);
  if (!reduced && level > 7) w.put(0, 1); // seq_tier[0]
  w.put(9, 4); w.put(8, 4); w.put(639, 10); w.put(359, 9);
  if (!reduced) w.put(0, 1); // frame_id_numbers_present_flag
  w.put(0, 3);
  if (!reduced) w.put(0, 7); // no order hints, screen content tools forced off
  w.put(0, 3);
  w.put(high, 1); w.put(0, 2); w.put(1, 1); // color_config, full range
  w.put(0, 4); w.end();
  Bytes r{0x81, uint8_t(level), uint8_t(high ? 0x4c : 0x0c), 0, 0x0a, uint8_t(w.data.size())};
  r.insert(r.end(), w.data.begin(), w.data.end());
  return r;
}

static bool start(const Bytes &r, codec::Config &c, uint32_t width = 640) {
  Bytes ext(8);
  vtwire::put32(ext.data(), 8 + r.size()); vtwire::put32(ext.data() + 4, cc("av1C"));
  ext.insert(ext.end(), r.begin(), r.end());
  vtwire::ImageDescription d;
  d.codec = cc("av01"); d.width = width; d.height = 360;
  d.extensions = ext.data(); d.extensionsSize = ext.size();
  return vtcontract::format(d, nullptr, &c);
}

int main() {
  unsigned checks = 0, failures = 0;
  const auto check = [&](bool ok, int line) {
    ++checks;
    if (!ok) { ++failures; std::printf("FAIL line %d\n", line); }
  };
#define CHECK(x) check((x), __LINE__)
  codec::Config c;
  const Bytes bare{0x81, 31, 0x0c, 0};
  CHECK(start(bare, c) && c.av1.level == 31 && c.hfiLevel() == 17 && c.s.level == 17);
  CHECK(!start(bare, c, 8194));
  for (unsigned level : {0u, 7u, 8u, 17u, 31u}) {
    for (bool high : {false, true}) for (bool reduced : {false, true}) {
      auto r = record(level, reduced, high);
      CHECK(start(r, c) && c.av1.level == level && c.av1.reducedHeader == reduced &&
            c.hfiLevel() == (level == 31 ? 17 : level) && c.s.level == c.hfiLevel() &&
            c.pixelFormat() == (high ? cc("xf20") : cc("420f")) && codec::nativeAdmitted(c));
      r[2] ^= 0x40;
      CHECK(!start(r, c));
      r[2] ^= 0x40;
      r.pop_back();
      CHECK(!start(r, c));
    }
  }
  for (unsigned level : {17u, 31u}) {
    auto r = record(level, false, false);
    r[1] = level == 31 ? 17 : 31; // same HFI index, different operating point 0
    CHECK(!start(r, c));
  }
  CHECK(!start(record(18, false, false), c));
  std::printf("AV1 level checks=%u failed=%u\n", checks, failures);
  return failures != 0;
}
