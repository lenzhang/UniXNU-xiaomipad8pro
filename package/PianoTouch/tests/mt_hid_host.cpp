// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of MtHid.h, the multitouch trackpad model PianoKeyboard's cover trackpad publishes (piano-keyboard-mt=1, Wn8030Piano.h
// CoverMt; the panel itself is a native touch screen, TouchNative.h), no hardware:
//   - the descriptor parsed (three application collections, report 0x02 with the buttons and X/Y, 0x3F of 16 bytes, 0x44 of 1387
//     bytes, primary usage Generic Desktop / Mouse); every feature answer's bytes and length, the size answer of report 0x01, the 0xDB
//     bundle's sub-reports each after its length, the 0xD9 surface; the frame header and the bit packing round trip at the extremes
//     (signed 13-bit X and Y, type, state, finger number, angle) against an independent decoder written from the field list (Linux
//     hid-magicmouse's reading of the same bytes: X = bytes 0-1, Y negated from bytes 1-3, state = byte 3 & 0xC0 0x80).
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. mt_hid_host.cpp -o /tmp/mt_hid_host && /tmp/mt_hid_host
#include "MtHid.h"
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

using namespace pianotouch;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ------------------------------------------------------------------------------------------------------- a small HID descriptor parser
struct ParsedReport {
  unsigned id = 0, bits = 0;
};
struct Parsed {
  std::vector<ParsedReport> input;
  std::vector<std::pair<unsigned, unsigned>> apps;   // usage page, usage of each application collection
  bool ok = true;
};
static Parsed parse(const uint8_t *d, unsigned n)
{
  Parsed p;
  unsigned page = 0, size = 0, count = 0, id = 0, depth = 0;
  std::vector<unsigned> usages;
  auto bitsFor = [&](unsigned rid) -> ParsedReport & {
    for (auto &r : p.input) if (r.id == rid) return r;
    p.input.push_back(ParsedReport{rid, 0});
    return p.input.back();
  };
  for (unsigned i = 0; i < n;) {
    const uint8_t b = d[i++];
    unsigned len = b & 3;
    if (len == 3) len = 4;
    if (i + len > n) { p.ok = false; break; }
    uint32_t v = 0;
    for (unsigned k = 0; k < len; ++k) v |= uint32_t(d[i + k]) << (8 * k);
    i += len;
    switch (b & 0xfc) {
    case 0x04: page = v; break;
    case 0x08: usages.push_back(v); break;
    case 0x74: size = v; break;
    case 0x94: count = v; break;
    case 0x84: id = v; break;
    case 0xa0:
      if (v == 1) p.apps.push_back({page, usages.empty() ? 0 : usages.back()});
      ++depth;
      usages.clear();
      break;
    case 0xc0: if (!depth) p.ok = false; --depth; break;
    case 0x80: bitsFor(id).bits += size * count; usages.clear(); break;
    default: break;
    }
  }
  if (depth) p.ok = false;
  return p;
}

static void testDescriptor()
{
  const Parsed p = parse(kMtDescriptor.bytes, kMtDescriptor.length);
  CHECK(p.ok);
  CHECK(kMtDescriptor.length <= sizeof kMtDescriptor.bytes);
  CHECK(p.apps.size() == 3);
  if (p.apps.size() == 3) {
    CHECK(p.apps[0].first == 0x01 && p.apps[0].second == 0x02);       // the primary usage: Generic Desktop / Mouse
    CHECK(p.apps[1].first == 0x0d && p.apps[1].second == 0x05);       // Digitizer / Touch Pad
    CHECK(p.apps[2].first == 0xff00 && p.apps[2].second == 0x0c);
  }
  unsigned b2 = 0, b3f = 0, b44 = 0;
  for (auto &r : p.input) {
    if (r.id == 0x02) b2 = r.bits;
    if (r.id == 0x3f) b3f = r.bits;
    if (r.id == 0x44) b44 = r.bits;
  }
  CHECK(b2 == 3 + 5 + 16 + 32);      // buttons, padding, X, Y, four constant bytes
  CHECK(b3f == 16 * 8);
  CHECK(b44 == 1387 * 8);
  CHECK(b44 / 8 + 1 >= kMtMaxReport); // MaxInputReportSize covers every frame
}

static void testFeatures()
{
  const MtSurface s{23680, 23680};
  uint8_t b[128];
  struct Want { uint8_t id; std::vector<uint8_t> bytes; };
  const Want wants[] = {
    {0x00, {0x00, 0x01}}, {0x02, {0x02, 0x01}}, {0xd1, {0xd1, 0x81}}, {0xc8, {0xc8, 0x08}}, {0x7f, {0x7f, 0, 0, 0, 0}},
    {0xd3, {0xd3, 0x01, 0x16, 0x1e, 0x03, 0x95, 0x00, 0x14, 0x1e, 0x62, 0x05, 0x00, 0x00}},
    {0xd0, {0xd0, 0x02, 0x01, 0x00, 0x14, 0x01, 0x00, 0x1e, 0x00, 0x02, 0x14, 0x02, 0x01, 0x0e, 0x02, 0x00}},
    {0xa1, {0xa1, 0x00, 0x00, 0x05, 0x00, 0xfc, 0x01}},
    {0xd9, {0xd9, 0x80, 0x5c, 0x00, 0x00, 0x80, 0x5c, 0x00, 0x00, 0x44, 0xe3, 0x52, 0xff, 0xbd, 0x1e, 0xe4, 0x26}},
  };
  for (const Want &w : wants) {
    const unsigned n = mtFeature(w.id, 0, s, b, sizeof b);
    CHECK(n == w.bytes.size());
    CHECK(n == mtFeatureBytes(w.id));
    CHECK(n && std::memcmp(b, w.bytes.data(), n) == 0);
    // the size answer of report 0x01 for it: 01 ID 00 LEN 00, LEN = the bytes after the ID
    const unsigned m = mtFeature(0x01, w.id, s, b, sizeof b);
    CHECK(m == 5 && b[0] == 0x01 && b[1] == w.id && b[2] == 0 && b[3] == w.bytes.size() - 1 && b[4] == 0);
  }
  CHECK(mtFeature(0x01, 0xdb, s, b, sizeof b) == 5 && b[3] == 0x49);   // the bundle's payload is 73 bytes
  CHECK(mtFeature(0x55, 0, s, b, sizeof b) == 0);                       // no such report
  // the bundle: DB 01, then each of D1 D3 D0 A1 D9 7F after its u16 LE length, equal to its own answer
  const unsigned n = mtFeature(0xdb, 0, s, b, sizeof b);
  CHECK(n == 74 && n == mtFeatureBytes(0xdb));
  CHECK(b[0] == 0xdb && b[1] == 0x01);
  unsigned at = 2;
  for (uint8_t id : {0xd1, 0xd3, 0xd0, 0xa1, 0xd9, 0x7f}) {
    const unsigned len = b[at] | b[at + 1] << 8;
    uint8_t one[64];
    const unsigned own = mtFeature(id, 0, s, one, sizeof one);
    CHECK(len == own);
    CHECK(at + 2 + len <= n && std::memcmp(b + at + 2, one, own) == 0);
    at += 2 + len;
  }
  CHECK(at == n);
  // a short buffer is never overrun
  uint8_t small[4] = {0xaa, 0xaa, 0xaa, 0xaa};
  CHECK(mtFeature(0xd9, 0, s, small, 3) == 17);
  CHECK(small[3] == 0xaa);
}

// An independent reading of a finger record, from the field list (as hid-magicmouse reads the same 9 bytes).
struct Read {
  int x, y, id, state2, typeBits, angle;
};
static Read readFinger(const uint8_t *t)
{
  Read r;
  r.x = int(int16_t(uint16_t((t[1] & 0x1f) << 8 | t[0]) << 3) >> 3);
  const int yraw = (t[3] & 0x03) << 11 | t[2] << 3 | t[1] >> 5;
  r.y = (yraw & 0x1000) ? yraw - 0x2000 : yraw;
  r.id = t[8] & 0x0f;
  r.state2 = t[3] & 0xc0;
  r.typeBits = (t[3] >> 2) & 7;
  r.angle = t[8] >> 5;
  return r;
}

static void testFrames()
{
  uint8_t out[kMtMaxReport];
  MtFinger f[3] = {
    {1, kMtMinX, kMtMaxY, kMtTypeIndex, kMtStateStart, kMtMajor, kMtMinor, kMtSize, kMtPressure},
    {2, kMtMaxX, kMtMinY, kMtTypeMiddle, kMtStateTouching, 30, 25, 12, 7},
    {15, -1, -1, kMtTypeThumb, kMtStateLift, 0, 0, 0, 0},
  };
  const unsigned n = mtFrame(f, 3, 0, 1000, out);
  CHECK(n == 12 + 27);
  CHECK(out[0] == 0x02 && out[1] == 0 && out[7] == 0x03 && out[8] == 0x31);
  for (unsigned i = 2; i <= 6; ++i) CHECK(out[i] == 0);
  const uint32_t t = uint32_t(out[9]) | uint32_t(out[10]) << 8 | uint32_t(out[11]) << 16;
  CHECK(t == ((1000u << 3) | 4));
  CHECK((t >> 3) == 1000 && (t & 7) == 4);
  for (unsigned i = 0; i < 3; ++i) {
    MtFinger back;
    mtUnpack(out + 12 + 9 * i, back);
    CHECK(back.x == f[i].x && back.y == f[i].y && back.id == f[i].id && back.type == f[i].type && back.state == f[i].state);
    CHECK(back.major == f[i].major && back.minor == f[i].minor && back.size == f[i].size && back.pressure == f[i].pressure);
    const Read r = readFinger(out + 12 + 9 * i);
    CHECK(r.x == f[i].x && r.y == f[i].y && r.id == f[i].id && r.angle == 4);
    CHECK(r.typeBits == f[i].type);
  }
  // hid-magicmouse's "down": byte 3 & 0xC0 == 0x80 exactly for the touching state
  CHECK(readFinger(out + 12 + 9).state2 == 0x80);
  CHECK(readFinger(out + 12).state2 != 0x80);
  // no finger active: TouchActive 2; the button alone: 3 and bit 0
  MtFinger gone = f[2];
  gone.state = kMtStateGone;
  CHECK(mtFrame(&gone, 1, 0, 5, out) == 21 && out[7] == 0x02);
  CHECK(mtFrame(nullptr, 0, 1, 5, out) == 12 && out[7] == 0x03 && out[1] == 1);
  // clamped coordinates, the timestamp's 21 bits wrap
  MtFinger far = f[0];
  far.x = 99999;
  far.y = -99999;
  mtFrame(&far, 1, 0, (1u << 21) + 7, out);
  MtFinger back;
  mtUnpack(out + 12, back);
  CHECK(back.x == kMtMaxX && back.y == kMtMinY);
  CHECK(((uint32_t(out[9]) | uint32_t(out[10]) << 8 | uint32_t(out[11]) << 16) >> 3) == 7);
}

int main()
{
  testDescriptor();
  testFeatures();
  testFrames();
  if (failures) {
    std::printf("mt_hid_host: %d FAILED\n", failures);
    return 1;
  }
  std::printf("mt_hid_host: all passed (descriptor %u bytes, frames up to %u bytes)\n", kMtDescriptor.length, kMtMaxReport);
  return 0;
}
