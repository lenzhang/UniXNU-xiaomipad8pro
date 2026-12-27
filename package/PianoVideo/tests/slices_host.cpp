// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Header and framing fixtures only. Synthetic CABAC bytes never go to a decoder.
#include "PianoVideoCodec.h"
#include "HEVCFixture.h"
#include <algorithm>
#include <cassert>
#include <cstdio>

using namespace hevcfixture;
using namespace pianovideo;
static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %d: %s\n", __LINE__, #x); } } while (0)

// Uniform grid, or two columns and rows with explicit first width and height.
static Bytes tiled(const Fixture &f, unsigned width = 0, unsigned height = 0,
                   unsigned columns = 2, unsigned rows = 2) {
  Writer p;
  p.ue(0); p.ue(0); p.put(1, 1); p.put(0, 6);
  p.ue(0); p.ue(0); p.se(0); p.put(0, 3); p.se(0); p.se(0); p.put(0, 4);
  p.put(1, 1); p.put(0, 1); // tiles, no WPP
  p.ue(columns - 1); p.ue(rows - 1); p.put(!width, 1);
  if (width) { p.ue(width - 1); p.ue(height - 1); }
  p.put(0, 5); p.ue(0); p.put(0, 2); p.end();
  Bytes hvcc(f.hvcc.begin(), f.hvcc.begin() + 23);
  appendConfigArray(hvcc, 32, f.vps);
  appendConfigArray(hvcc, 33, f.sps);
  appendConfigArray(hvcc, 34, p.nal(34));
  return hvcc;
}

static Bytes segment(const hevc::Config &c, unsigned address, bool dependent = false,
                     unsigned entries = 0, unsigned bits = 1, uint32_t minusOne = 0,
                     unsigned payload = 1) {
  Writer w;
  w.put(!address, 1); w.put(0, 1); w.ue(c.p.id);
  if (address) {
    if (c.p.dependent) w.put(dependent, 1);
    w.put(address, hevc::ceilLog2(c.s.ctbs()));
  }
  if (!dependent) { w.ue(2); w.se(0); }
  if (c.p.tiles || c.p.wpp) {
    w.ue(entries);
    if (entries) {
      w.ue(bits - 1);
      if (bits <= 32) for (unsigned i = 0; i < entries; ++i) w.put(minusOne, bits);
    }
  }
  w.end();
  w.data.insert(w.data.end(), payload, 0x80);
  return w.nal(19);
}

static Bytes unit(const Bytes &nal) {
  Bytes au;
  append(au, nal);
  return au;
}

// Independent byte-for-byte expectation, including the three parameter NALs.
static void roundTrip(const codec::Config &c, const Bytes &au, unsigned slices, unsigned seis = 0) {
  const auto &h = c.hevc;
  Bytes expected;
  auto add = [&](const uint8_t *p, uint32_t n) {
    expected.insert(expected.end(), {0, 0, 0, 1});
    expected.insert(expected.end(), p, p + n);
  };
  add(h.vps, h.vpsBytes); add(h.sps, h.spsBytes); add(h.pps, h.ppsBytes);
  unsigned vcl = 0, prefix = 0;
  for (size_t pos = 0; pos < au.size();) {
    assert(au.size() - pos >= 7);
    const uint32_t len = nal::be32(&au[pos]);
    assert(len >= 3 && len <= au.size() - pos - 4);
    const auto type = au[pos + 4] >> 1;
    vcl += type < 32; prefix += type == 39;
    add(&au[pos + 4], len);
    pos += len + 4;
  }
  CHECK(vcl == slices && prefix == seis);
  const uint32_t cap = expected.size();
  Bytes out(cap + 1, 0xa5);
  codec::Picture pic;
  CHECK(codec::accessUnit(au.data(), au.size(), c, &pic, cap) && pic.idr && pic.decodeFrames == 1);
  CHECK(!codec::normalize(au.data(), au.size(), out.data(), cap - 1, c, true));
  for (bool prepend : {false, true}) {
    const unsigned skip = prepend ? 0 : c.parameterBytes();
    const auto n = codec::normalize(au.data(), au.size(), out.data(), cap, c, prepend);
    CHECK(n == cap - skip && std::equal(expected.begin() + skip, expected.end(), out.begin()));
    CHECK(out[cap - skip] == 0xa5);
    CHECK(codec::normalized(out.data(), n, c, &pic, cap) && pic.idr && pic.decodeFrames == 1);
  }
}

static void reject(const codec::Config &c, const Bytes &au) {
  Bytes out(au.size() + c.parameterBytes(), 0xa5);
  CHECK(!codec::accessUnit(au.data(), au.size(), c));
  CHECK(!codec::normalize(au.data(), au.size(), out.data(), out.size(), c, true));
  CHECK(std::all_of(out.begin(), out.end(), [](uint8_t b) { return b == 0xa5; }));
}

static void pictures(unsigned depth) {
  Vui vui;
  vui.fullRange = true;
  Fixture f(depth, false, 1920, 1088, 120, 8, 2, &vui);
  codec::Config c;
  assert(codec::parseHevc(f.hvcc.data(), f.hvcc.size(), c));
  CHECK(c.s.codedHeight == 1088 && c.pscHeight() == 1080 && c.depth == depth &&
        (c.s.color & avc::kFullRange) && codec::nativeAdmitted(c));
  const auto &h = c.hevc;
  Bytes many;
  for (unsigned i = 0; i < 64; ++i) append(many, encoderInfoSei(16));
  for (unsigned i = 0; i < 128; ++i) append(many, segment(h, i));
  roundTrip(c, many, 128, 64);
  auto bad = many;
  bad.pop_back();
  reject(c, bad);
  bad = many;
  std::fill_n(bad.begin(), 4, 0xff);
  reject(c, bad);
  for (unsigned address : {0u, 1u, 127u, 510u}) {
    bad = many; append(bad, segment(h, address)); reject(c, bad);
  }
  bad = many; append(bad, f.sps); reject(c, bad);
  bad = unit(f.pps); bad.back() ^= 1; append(bad, segment(h, 0)); reject(c, bad);
  for (bool uniform : {false, true}) {
    const unsigned col = uniform ? 15 : 5, row = uniform ? 8 : 3;
    const auto hvcc = uniform ? tiled(f) : tiled(f, col, row);
    assert(codec::parseHevc(hvcc.data(), hvcc.size(), c) && h.p.tiles && h.p.dependent);
    // Each tile has two segments. The next tile can start at a smaller raster address.
    Bytes tiles;
    for (unsigned start : {0u, col, row * 30, row * 30 + col}) {
      append(tiles, segment(h, start));
      append(tiles, segment(h, start + 30, true));
    }
    roundTrip(c, tiles, 8);
    roundTrip(c, unit(segment(h, 0, false, 3, 2, 2, 10)), 1);
    reject(c, unit(segment(h, 0, false, 3, 2, 2, 9)));
    bad = unit(segment(h, 0));
    append(bad, segment(h, col)); append(bad, segment(h, 30));
    reject(c, bad); // raster order returns to the previous tile
    bad = unit(segment(h, 0)); append(bad, segment(h, 30, true)); append(bad, segment(h, 30));
    reject(c, bad);
  }
  for (auto hvcc : {tiled(f, 30, 3), tiled(f, 5, 17)})
    CHECK(!codec::parseHevc(hvcc.data(), hvcc.size(), c));
}

static void entryTable() {
  Fixture f(8, true, 8192, 4352, 183);
  codec::Config c;
  assert(codec::parseHevc(f.hvcc.data(), f.hvcc.size(), c));
  const auto &h = c.hevc;
  // Exercise the host table reader across its former cutoff. These artificial
  // offsets test framing and emulation prevention, not a conforming WPP encode.
  for (unsigned count : {67u, 8192u, 8193u, h.s.ctbs() - 1}) {
    auto data = segment(h, 0, false, count, 1, 0, count + 1);
    roundTrip(c, unit(data), 1);
    data.pop_back();
    reject(c, unit(data)); // the last entry needs a nonempty final substream
    data.resize(12);
    reject(c, unit(data)); // truncated table with a valid outer NAL length
  }
  reject(c, unit(segment(h, 0, false, h.s.ctbs(), 1, 0, h.s.ctbs() + 1)));
  reject(c, unit(segment(h, 0, false, 1, 33)));
  reject(c, unit(segment(h, 0, false, 1, 32, UINT32_MAX, 2)));
  roundTrip(c, unit(segment(h, 0, false, 2, 32, 0, 3)), 1);

  // Exercise both last internal boundaries, including uneven division of
  // 128 by 20 and 68 by 22. Start a second segment one CTB row into each tile.
  const auto grid = tiled(f, 0, 0, 20, 22);
  assert(codec::parseHevc(grid.data(), grid.size(), c));
  Bytes tiles;
  for (unsigned y = 0; y < 22; ++y) for (unsigned x = 0; x < 20; ++x) {
    const unsigned start = (y * 68 / 22) * 128 + x * 128 / 20;
    append(tiles, segment(h, start));
    append(tiles, segment(h, start + 128, true));
  }
  roundTrip(c, tiles, 880);
}

int main() {
  pictures(8);
  pictures(10);
  entryTable();
  std::printf("HEVC slices checks=%u failed=%u\n", checks, failures);
  return failures != 0;
}
