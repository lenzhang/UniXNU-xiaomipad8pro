// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// AV1 admission: the av1C records (the four header bytes, the real 18-byte one, the 20/21-byte Chrome/YouTube
// shapes written bit by bit, the sequence header's optional parts), the level table, the envelope (and its
// computed wide extension), the bounded temporal-unit OBU walk, and the VT contract's av1C path (dsta, the
// refused-av1C line, the dfrm fdsc dictionary).
// c++ -std=c++20 -O2 -Wall -Wextra -Werror -I .. -I ../vt -I ../../include av1_host.cpp -o /tmp/av1_host && /tmp/av1_host
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "vt/PianoVideoVTWire.h"
#include "vt/PianoVideoCodec.h"
#include "vt/PianoVideoVTContract.h"
#include "EightKFixture.h"
using namespace pianovideo;
using vtwire::cc;
using eightkfixture::kAv1C1080;
using eightkfixture::kAv1C1080Ten;
using eightkfixture::kAv1C8K;
static unsigned failures, checks;
#define CHECK(x) do { ++checks; if (!(x)) { std::printf("FAIL %u: %s\n", __LINE__, #x); ++failures; } } while (0)
static codec::Config admitted(uint32_t level, uint32_t width, uint32_t height, uint32_t csp = 0) {
  codec::Config c;
  const uint8_t av1C[4] = {0x81, uint8_t(level & 31), uint8_t(0x0c | csp), 0};   // 4:2:0: subs_x=1, subs_y=1
  CHECK(codec::parseAv1(av1C, sizeof av1C, c));
  c.av1.width = width; c.av1.height = height; c.s.width = width; c.s.height = height;
  c.s.codedWidth = width; c.s.codedHeight = height;
  CHECK(c.valid());
  return c;
}
// OBU builders. hdr: forbidden(1) type(4) ext(1) hasSize(1) reserved(1).
static std::vector<uint8_t> obu(uint32_t type, const std::vector<uint8_t> &body, bool hasSize = true, bool ext = false) {
  std::vector<uint8_t> o;
  o.push_back(uint8_t((type << 3) | (ext ? 4 : 0) | (hasSize ? 2 : 0)));
  if (ext) o.push_back(0);
  if (hasSize) {
    uint32_t size = uint32_t(body.size());
    for (;;) {
      if (size < 128) { o.push_back(uint8_t(size)); break; }
      o.push_back(uint8_t((size & 0x7f) | 0x80));
      size >>= 7;
    }
  }
  o.insert(o.end(), body.begin(), body.end());
  return o;
}
static std::vector<uint8_t> join(const std::vector<std::vector<uint8_t>> &parts) {
  std::vector<uint8_t> all;
  for (const auto &p : parts) all.insert(all.end(), p.begin(), p.end());
  return all;
}
// An OBU header with every field under the test's hand: forbidden(1) type(4) ext(1) hasSize(1) reserved(1), the
// extension byte when ext, a one- or two-byte leb128 size when hasSize.
static std::vector<uint8_t> obuEx(uint32_t type, const std::vector<uint8_t> &body, bool hasSize = true, bool ext = false,
                                  uint8_t extByte = 0, bool reservedBit = false, bool forbidden = false) {
  std::vector<uint8_t> o;
  o.push_back(uint8_t((forbidden ? 0x80 : 0) | (type << 3) | (ext ? 4 : 0) | (hasSize ? 2 : 0) | (reservedBit ? 1 : 0)));
  if (ext) o.push_back(extByte);
  if (hasSize) {
    uint32_t size = uint32_t(body.size());
    for (;;) {
      if (size < 128) { o.push_back(uint8_t(size)); break; }
      o.push_back(uint8_t((size & 0x7f) | 0x80));
      size >>= 7;
    }
  }
  o.insert(o.end(), body.begin(), body.end());
  return o;
}
// The av1C record: its four bytes (Main 8-bit 4:2:0 main tier, the level) and the configOBUs tail.
static std::vector<uint8_t> av1Record(uint32_t level, const std::vector<uint8_t> &tail, uint8_t byte2 = 0x0c, uint8_t byte3 = 0) {
  std::vector<uint8_t> r = {0x81, uint8_t(level), byte2, byte3};
  r.insert(r.end(), tail.begin(), tail.end());
  return r;
}
// The parser's refusing branch, or "" when the record is admitted.
static const char *reasonOf(const std::vector<uint8_t> &record) {
  av1::Config c;
  const char *reason = nullptr;
  av1::parseAv1C(record.data(), uint32_t(record.size()), c, &reason);
  return reason ? reason : "";
}
// sequence_header_obu() written bit by bit in the specification's order (AV1 5.5.1-5.5.2): f(n, v) is n bits,
// uvlc() the 4.10.3 code, finish() the trailing one bit and the zero padding.
struct SeqBits {
  std::vector<uint8_t> out;
  unsigned used = 0;
  void bit(bool b) { if (!used) out.push_back(0); if (b) out.back() |= uint8_t(0x80 >> used); used = (used + 1) % 8; }
  void f(unsigned n, uint32_t v) { for (unsigned i = n; i; --i) bit(((v >> (i - 1)) & 1) != 0); }
  void uvlc(uint32_t v) {   // 0xffffffff is 32 leading zeros and the stop bit, no value bits
    uint64_t x = uint64_t(v) + 1;
    unsigned zeros = 0;
    while (x >> 1) { ++zeros; x >>= 1; }
    f(zeros, 0); bit(true);
    if (zeros < 32) f(zeros, v);
  }
  void finish() { bit(true); while (used) bit(false); }
};
// Which optional parts a written sequence header carries.
struct Seq {
  uint32_t level = 0, width = 640, height = 360;
  bool reduced = false, timing = false, equal = true, model = false, forThisOp = true, delay = false;
  bool orderHint = true, color = true, frameId = false, high = false, mono = false;
  uint32_t chooseSc = 1, forceSc = 0, chooseImv = 1, forceImv = 0;   // screen-content tools, integer MV
  uint32_t ops = 0;                  // operating_points_cnt_minus_1
  uint32_t opLevel = 0;              // seq_level_idx of the operating points beyond the first
  uint32_t dispOffset = 1;           // disp_pt_offset
  uint32_t primaries = 1, transfer = 1, matrix = 1;   // BT.709, not sRGB
  bool profileLie = false;           // seq_profile 1 against the record's 0
  bool dirtyPadding = false;         // a set bit after the trailing one
};
static std::vector<uint8_t> sequenceHeader(const Seq &s) {
  SeqBits b;
  b.f(3, s.profileLie ? 1 : 0); b.f(1, 0); b.f(1, s.reduced);
  if (s.reduced) {
    b.f(5, s.level);                                          // seq_level_idx[0]
  } else {
    b.f(1, s.timing);
    if (s.timing) {
      b.f(32, 1); b.f(32, 60);                                // num_units_in_display_tick, time_scale
      b.f(1, s.equal);
      if (s.equal) b.uvlc(s.dispOffset);
      b.f(1, s.model);
      if (s.model) {                                          // decoder_model_info(): 47 bits
        b.f(5, 31);                                           // buffer_delay_length_minus_1: 32-bit delays
        b.f(32, 1000);                                        // num_units_in_decoding_tick
        b.f(5, 31); b.f(5, 31);
      }
    }
    b.f(1, s.delay);
    b.f(5, s.ops);
    for (uint32_t i = 0; i <= s.ops; ++i) {
      b.f(12, 0);                                             // operating_point_idc[i]
      const uint32_t level = i ? s.opLevel : s.level;
      b.f(5, level);
      if (level > 7) b.f(1, 0);                               // seq_tier[i]
      if (s.model) {
        b.f(1, s.forThisOp);
        if (s.forThisOp) { b.f(32, 0xdeadbeef); b.f(32, 0x01234567); b.f(1, 1); }
      }
      if (s.delay) { b.f(1, 1); b.f(4, 3); }
    }
  }
  const auto bitsOf = [](uint32_t v) { unsigned n = 1; while (v >>= 1) ++n; return n; };
  b.f(4, bitsOf(s.width - 1) - 1); b.f(4, bitsOf(s.height - 1) - 1);
  b.f(bitsOf(s.width - 1), s.width - 1); b.f(bitsOf(s.height - 1), s.height - 1);
  if (!s.reduced) { b.f(1, s.frameId); if (s.frameId) { b.f(4, 3); b.f(3, 2); } }
  b.f(3, 7);                                                  // 128x128 superblock, filter intra, intra edge filter
  if (!s.reduced) {
    b.f(4, 15);
    b.f(1, s.orderHint);
    if (s.orderHint) b.f(2, 3);
    b.f(1, s.chooseSc);
    if (!s.chooseSc) b.f(1, s.forceSc);
    if (s.chooseSc || s.forceSc) {
      b.f(1, s.chooseImv);
      if (!s.chooseImv) b.f(1, s.forceImv);
    }
    if (s.orderHint) b.f(3, 7);
  }
  b.f(3, 3);
  b.f(1, s.high); b.f(1, s.mono);                             // color_config()
  b.f(1, s.color);
  if (s.color) { b.f(8, s.primaries); b.f(8, s.transfer); b.f(8, s.matrix); }
  b.f(1, 1); b.f(2, 0); b.f(1, 0);
  b.f(1, 1);                                                  // film_grain_params_present
  b.finish();
  if (s.dirtyPadding && b.used == 0 && b.out.size()) b.out.back() |= 1;
  return b.out;
}
// A record whose tail is one sized SEQUENCE_HEADER OBU (0x0a: the type, the size field).
static std::vector<uint8_t> seqRecord(const Seq &s) {
  return av1Record(s.level, obuEx(1, sequenceHeader(s)));
}
// A dsta request as Chrome's VideoToolbox sends one: the ImageDescription (86-byte header, the av1C atom, an
// nclc colr atom for BT.709, the four zero bytes QuickTime extensions end in) inside a ",fds" "=fds" parameter.
static std::vector<uint8_t> dstaMessage(uint32_t width, uint32_t height, const std::vector<uint8_t> &av1c, uint32_t type = cc("dsta")) {
  const uint32_t extBytes = 8 + uint32_t(av1c.size()) + 18 + 4, image = 86 + extBytes, total = vtwire::HeaderBytes + 16 + image;
  std::vector<uint8_t> request(total);
  uint8_t uuid[16] = {};
  vtwire::Writer w(request.data(), total);
  w.header(type, vtwire::FlagRequest, uuid, 103);
  auto *p = request.data() + vtwire::HeaderBytes, *d = p + 16;
  vtwire::put32(p, 16 + image); vtwire::put32(p + 4, cc("para")); vtwire::put32(p + 8, cc(",fds")); vtwire::put32(p + 12, cc("=fds"));
  vtwire::put32(d, image); vtwire::put32(d + 4, cc("av01"));
  d[32] = uint8_t(width >> 8); d[33] = uint8_t(width); d[34] = uint8_t(height >> 8); d[35] = uint8_t(height);
  vtwire::put32(d + 86, 8 + uint32_t(av1c.size())); vtwire::put32(d + 90, cc("av1C"));
  std::memcpy(d + 94, av1c.data(), av1c.size());
  auto *colr = d + 94 + av1c.size();
  const uint8_t nclc[10] = {'n', 'c', 'l', 'c', 0, 1, 0, 1, 0, 1};   // BT.709 primaries, transfer, matrix
  vtwire::put32(colr, 18); vtwire::put32(colr + 4, cc("colr"));
  std::memcpy(colr + 8, nclc, sizeof nclc);
  return request;
}
// The dfrm fdsc's SampleDescriptionExtensionAtoms: entries keyed by name (strk) or by position (idxk), each a
// keyv atom of the key and a datv holding a bplist data object.
static void appendAtom(std::vector<uint8_t> &out, uint32_t type, const void *p, uint32_t n) {
  const auto at = out.size();
  out.resize(at + 8 + n);
  vtwire::put32(out.data() + at, 8 + n); vtwire::put32(out.data() + at + 4, type);
  if (n) std::memcpy(out.data() + at + 8, p, n);
}
static std::vector<uint8_t> dataPlist(const std::vector<uint8_t> &bytes) {
  vtwire::Plist pl;
  uint8_t buf[4096];
  const int top = pl.data(bytes.data(), uint32_t(bytes.size()));
  const unsigned n = pl.write(top, buf, sizeof buf);
  return std::vector<uint8_t>(buf, buf + n);
}
static std::vector<uint8_t> namedEntry(const char *name, uint32_t type, const std::vector<uint8_t> &value) {
  vtwire::Plist pl;
  uint8_t text[128];
  const unsigned n = pl.write(pl.string(name), text, sizeof text);
  std::vector<uint8_t> body;
  appendAtom(body, cc("strk"), text, n);
  appendAtom(body, type, value.data(), uint32_t(value.size()));
  std::vector<uint8_t> out;
  appendAtom(out, cc("keyv"), body.data(), uint32_t(body.size()));
  return out;
}
static std::vector<uint8_t> indexedEntry(unsigned key, uint32_t type, const std::vector<uint8_t> &value) {
  const uint8_t idx[2] = {uint8_t(key), uint8_t(key >> 8)};
  std::vector<uint8_t> body;
  appendAtom(body, cc("idxk"), idx, 2);
  appendAtom(body, type, value.data(), uint32_t(value.size()));
  std::vector<uint8_t> out;
  appendAtom(out, cc("keyv"), body.data(), uint32_t(body.size()));
  return out;
}
// The fdsc atom of a dfrm: mdia vide, codc av01, vdim, and the extensions dictionary holding the entries.
static std::vector<uint8_t> av1Fdsc(uint32_t width, uint32_t height, const std::vector<std::vector<uint8_t>> &entries) {
  std::vector<uint8_t> described;
  for (const auto &e : entries) described.insert(described.end(), e.begin(), e.end());
  const auto dict49 = indexedEntry(49, cc("dict"), described);
  std::vector<uint8_t> extn;
  appendAtom(extn, cc("dict"), dict49.data(), uint32_t(dict49.size()));
  const uint32_t media = cc("vide"), codec = cc("av01");
  const uint8_t dims[8] = {uint8_t(width), uint8_t(width >> 8), 0, 0, uint8_t(height), uint8_t(height >> 8), 0, 0};
  std::vector<uint8_t> fdsc;
  appendAtom(fdsc, cc("mdia"), &media, 4); appendAtom(fdsc, cc("codc"), &codec, 4);
  appendAtom(fdsc, cc("vdim"), dims, 8); appendAtom(fdsc, cc("extn"), extn.data(), uint32_t(extn.size()));
  return fdsc;
}
int main() {
  // The av1C record: exactly the four header bytes (0x81 marker/version), Main profile 0,
  // 8-bit 4:2:0 monochrome-free, main tier. Levels 0..17 and maximum parameters (31) admitted.
  codec::Config c;
  const uint8_t rec[4] = {0x81, 0x00, 0x0c, 0x00};   // level 0 (2.0), 4:2:0, csp unknown
  CHECK(codec::parseAv1(rec, sizeof rec, c) && c.av1.profile == 0 && c.av1.level == 0 && c.av1.bitDepth == 8);
  for (uint32_t n : {0u, 3u, 5u, 8u}) {
    uint8_t bad[8] = {};
    memcpy(bad, rec, n < sizeof rec ? n : sizeof rec);
    CHECK(!codec::parseAv1(bad, n, c));
  }
  { uint8_t bad[4] = {0x82, 0, 0, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); }   // version 2
  { uint8_t bad[4] = {0x01, 0, 0, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); }   // marker 0
  { uint8_t bad[4] = {0x81, 0x20, 0, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // profile 1
  { uint8_t bad[4] = {0x81, 0x40, 0, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // profile 2
  { uint8_t bad[4] = {0x81, 0xc0, 0, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // profile 7
  { uint8_t bad[4] = {0x81, 0x12, 0, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // level 18
  { uint8_t ok[4] = {0x81, 31, 0x0c, 0}; CHECK(codec::parseAv1(ok, sizeof ok, c) && c.av1.level == 31 && c.hfiLevel() == 17); }
  { uint8_t bad[4] = {0x81, 0, 0x80, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // high tier
  { uint8_t bad[4] = {0x81, 0, 0x40, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // 10-bit 4:4:4 (non-4:2:0)
  { uint8_t ok[4] = {0x81, 0, 0x4c, 0}; CHECK(codec::parseAv1(ok, sizeof ok, c) && c.av1.bitDepth == 10 && c.depth == 10 &&
                                              c.av1.pixelFormat() == cc("x420") && c.pixelFormat() == cc("x420")); } // 10-bit 4:2:0 admitted
  { uint8_t bad[4] = {0x81, 0, 0x20, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // twelve_bit
  { uint8_t bad[4] = {0x81, 0, 0x2c, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // twelve_bit 4:2:0
  { uint8_t bad[4] = {0x81, 0, 0x6c, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // high_bitdepth + twelve_bit 4:2:0
  { uint8_t bad[4] = {0x81, 0, 0x10, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // monochrome
  { uint8_t bad[4] = {0x81, 0, 0x1c, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // monochrome 4:2:0
  { uint8_t bad[4] = {0x81, 0, 0x5c, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // 10-bit monochrome 4:2:0
  { uint8_t bad[4] = {0x81, 0, 0x0c, 0}; CHECK(codec::parseAv1(bad, sizeof bad, c)); }   // 4:2:0 (x=y=1)
  { uint8_t bad[4] = {0x81, 0, 0x04, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // subs x=0 (4:2:2)
  { uint8_t bad[4] = {0x81, 0, 0x08, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // subs y=0
  { uint8_t bad[4] = {0x81, 0, 0x44, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // 10-bit subs x=0 (4:2:2)
  { uint8_t bad[4] = {0x81, 0, 0x48, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // 10-bit subs y=0
  { uint8_t bad[4] = {0x81, 0, 0x03, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // x=y=0 (4:4:4), whatever csp says
  { uint8_t bad[4] = {0x81, 0, 0x0e, 0}; CHECK(codec::parseAv1(bad, sizeof bad, c)); }   // csp colocated ok
  // A reserved chroma_sample_position (3) rides on a 4:2:0 record that stays admitted: the position is never
  // sent to the firmware. So do byte 3's reserved bits (AV1-ISOBMFF 2.3.3: "SHALL be ignored by readers").
  { uint8_t ok[4] = {0x81, 0, 0x0f, 0}; CHECK(codec::parseAv1(ok, sizeof ok, c) && c.av1.chromaSamplePosition == 3); }
  { uint8_t ok[4] = {0x81, 0, 0x0c, 0x20}; CHECK(codec::parseAv1(ok, sizeof ok, c)); }   // byte3 reserved
  { uint8_t ok[4] = {0x81, 0, 0x0c, 0xe0}; CHECK(codec::parseAv1(ok, sizeof ok, c)); }   // byte3 reserved, delay absent
  { uint8_t ok[4] = {0x81, 0, 0x0c, 0x1f}; CHECK(codec::parseAv1(ok, sizeof ok, c)); }   // initial_presentation_delay 16
  { uint8_t ok[4] = {0x81, 0, 0x0c, 0xff}; CHECK(codec::parseAv1(ok, sizeof ok, c)); }   // reserved, delay, together
  { uint8_t ok[4] = {0x81, 0, 0x0c, 0x10}; CHECK(codec::parseAv1(ok, sizeof ok, c)); }   // ipd_present ok
  // The level table: the V4L2 av1_level menu index equals seq_level_idx (2.0 = 0 .. 6.1 = 17).
  for (auto [level, index] : {std::pair<uint32_t, uint32_t>{0u, 0u}, {12u, 12u}, {13u, 13u}, {17u, 17u}}) {
    const uint8_t r[4] = {0x81, uint8_t(level), 0x0c, 0};
    CHECK(codec::parseAv1(r, sizeof r, c) && c.av1.hfiLevel() == index && c.av1.hfiProfile() == 0 && c.av1.hfiTier() == 0);
  }
  // same() covers every admitted field; the format and pixel format follow av01/420v.
  const codec::Config a = admitted(0, 1280, 720), b = admitted(0, 1280, 720);
  CHECK(a.same(b) && a.format() == cc("av01") && a.pixelFormat() == cc("420v") && a.parameterBytes() == 0);
  const codec::Config t = admitted(8, 1280, 720);
  CHECK(!a.same(t) && t.hfiLevel() == 8);
  { codec::Config d = a; d.av1.chromaSamplePosition = 2; CHECK(!a.same(d)); }
  // The envelope: active 96..1920x96..1080 (coded 1088) without the wide reservation.
  CHECK(codec::nativeAdmitted(admitted(0, 1280, 720)));
  CHECK(codec::nativeAdmitted(admitted(0, 1920, 1080)));
  CHECK(codec::nativeAdmitted(admitted(17, 96, 96)));
  for (auto [w, h] : {std::pair<uint32_t, uint32_t>{1921u, 1080u}, {1920u, 1081u}, {95u, 720u}, {1280u, 95u}, {3840u, 2160u}})
    CHECK(!codec::nativeAdmitted(admitted(0, w, h)));
  // The wide reservation extends the envelope to 7680x4320 (coded 4352) only while the whole
  // reserved layout (two scratch generations, MaxN DPB/RAW pairs and their guards) fits the arena.
  CHECK(!codec::nativeAdmitted(admitted(0, 3840, 2160)));
  CHECK(codec::nativeAdmitted(admitted(0, 3840, 2160), true));
  CHECK(codec::nativeAdmitted(admitted(0, 2560, 1440), true));
  CHECK(!codec::nativeAdmitted(admitted(0, 8194, 2160), true));
  CHECK(!codec::nativeAdmitted(admitted(0, 7680, 4360), true));
  // The bounded temporal-unit walk. A key frame TU: TD, SEQ (profile byte 0), FRAME (show_existing 0, frame_type 0).
  const std::vector<uint8_t> td = obu(2, {}), seq = obu(1, {0x00, 1, 2, 3}), frameKey = obu(6, {0x00, 9, 9});
  const std::vector<uint8_t> keyTu = join({td, seq, frameKey});
  codec::Picture pic;
  CHECK(codec::accessUnit(keyTu.data(), uint32_t(keyTu.size()), a, &pic) && pic.idr && !pic.showExisting && pic.reference);
  // A multi-OBU temporal unit is one sample: frame-header + tile-group shapes parse the same way.
  const std::vector<uint8_t> fh = obu(3, {0x00, 1}), tiles = obu(4, {2, 3, 4, 5});
  const std::vector<uint8_t> fhTu = join({td, fh, tiles});
  CHECK(codec::accessUnit(fhTu.data(), uint32_t(fhTu.size()), a, &pic) && pic.idr);
  // Inter and show-existing frames: the first FRAME/FRAME_HEADER byte decides.
  const std::vector<uint8_t> inter = obu(6, {0x40, 9}), show = obu(6, {0x80, 9}), interNh = obu(6, {0x60, 9});
  const std::vector<uint8_t> interTu = join({td, inter});
  CHECK(codec::accessUnit(interTu.data(), uint32_t(interTu.size()), a, &pic) && !pic.idr && !pic.showExisting && pic.reference);
  const std::vector<uint8_t> showTu = join({td, show});
  CHECK(codec::accessUnit(showTu.data(), uint32_t(showTu.size()), a, &pic) && pic.showExisting && !pic.idr && !pic.reference);
  CHECK(codec::accessUnit(join({td, interNh}).data(), uint32_t(join({td, interNh}).size()), a, &pic) && !pic.idr);   // show_frame 0 (alt-ref shape)
  // Structural refusals.
  CHECK(!codec::accessUnit(keyTu.data(), uint32_t(keyTu.size()), a, &pic, 4));            // above the cap
  { auto bad = keyTu; bad.push_back(0);                                                 // trailing garbage byte
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  { auto bad = keyTu; bad[2] |= 0x80;                                                   // the SEQ OBU's forbidden bit
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  // The OBU reserved bit and the extension byte's reserved bits are "ignored by a decoder" (AV1 6.2.2-6.2.3):
  // the same key frame temporal unit with either set still parses as the same picture.
  { auto ok = keyTu; ok[2] |= 1;
    CHECK(codec::accessUnit(ok.data(), uint32_t(ok.size()), a, &pic) && pic.idr && pic.reference); }
  { auto ok = join({td, obuEx(6, {0x00, 9}, true, true, 7)});                            // the extension's reserved bits
    CHECK(codec::accessUnit(ok.data(), uint32_t(ok.size()), a, &pic) && pic.idr); }
  { auto ok = join({td, obuEx(6, {0x00, 9}, true, true, 0x15)});                         // temporal id 0, spatial id 2, reserved 5
    CHECK(codec::accessUnit(ok.data(), uint32_t(ok.size()), a, &pic) && pic.idr); }
  { auto ok = keyTu; ok.push_back(0x78);                                                 // a one-byte open padding OBU ends the unit
    CHECK(codec::accessUnit(ok.data(), uint32_t(ok.size()), a, &pic) && pic.idr); }
  // A sized reserved OBU type (0, 9..14) is skipped the same way; a temporal unit without a frame is still not a
  // picture, and an unsized type 0 is still the trailing garbage byte.
  { for (uint32_t type : {0u, 9u, 10u, 14u}) { const auto ok = join({td, obuEx(type, {0x55}), frameKey});
      CHECK(codec::accessUnit(ok.data(), uint32_t(ok.size()), a, &pic) && pic.idr); } }
  { auto bad = join({td, obu(9, {0})});                                                 // no frame at all
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  { auto bad = join({td, obu(0, {0})});
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  { auto bad = join({td, frameKey}); bad.push_back(0x00);                               // unsized type 0: the garbage byte
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  { auto good = obu(6, {0x00, 9});                                                      // obu_size past the sample
    good[1] = 0xff; good[2] = 0x7f;
    auto bad = join({td, good});
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  { const std::vector<uint8_t> tilesOnly = join({obu(4, {2, 3}), obu(8, {4})});         // tile data alone: the
    CHECK(!codec::accessUnit(tilesOnly.data(), uint32_t(tilesOnly.size()), a, &pic)); }   // incomplete-TU refusal
  { const std::vector<uint8_t> padOnly = obu(15, {0});
    CHECK(!codec::accessUnit(padOnly.data(), uint32_t(padOnly.size()), a, &pic)); }
  { const std::vector<uint8_t> tdSeq = join({td, seq});                                 // no frame at all
    CHECK(!codec::accessUnit(tdSeq.data(), uint32_t(tdSeq.size()), a, &pic)); }
  { const std::vector<uint8_t> seq2 = obu(1, {0x20, 1});                                // SEQ profile 1 vs av1C 0
    auto bad = join({td, seq2, frameKey});
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  { const uint8_t open[] = {uint8_t(6 << 3 | 0), 0x00, 9};                              // an open OBU (no size) is
    CHECK(codec::accessUnit(open, sizeof open, a, &pic) && pic.idr); }                    // legal as the only, last OBU
  { const uint8_t openThen[] = {uint8_t(2 << 3 | 0), uint8_t(6 << 3 | 0), 0x00, 9};     // an open OBU must end the unit
    CHECK(!codec::accessUnit(openThen, sizeof openThen, a, &pic)); }
  { const uint8_t one[] = {0x02};                                                       // a one-byte tail is never a header
    CHECK(!codec::accessUnit(one, sizeof one, a, &pic)); }
  // The records real clients send. The 18-byte one (av1-1080p30-8bit.mp4, EightKFixture.h: Main 8-bit,
  // seq_level_idx 8, initial display delay present, color described, screen-content tools chosen) is admitted
  // with its level, and so are its four header bytes alone.
  const auto parses = [](const std::vector<uint8_t> &r, codec::Config &into) {
    return codec::parseAv1(r.data(), uint32_t(r.size()), into);
  };
  {
    const std::vector<uint8_t> r1080(kAv1C1080, kAv1C1080 + sizeof kAv1C1080), four(kAv1C1080, kAv1C1080 + 4);
    codec::Config cfg;
    CHECK(parses(r1080, cfg) && cfg.av1.level == 8 && cfg.av1.bitDepth == 8 && cfg.av1.profile == 0 && !cfg.av1.tier);
    CHECK(parses(four, cfg) && cfg.av1.level == 8);
    CHECK(codec::parseAv1(kAv1C8K, sizeof kAv1C8K, cfg) && cfg.av1.level == 16);
  }
  // Chrome/YouTube's shapes: timing info absent, initial display delay absent, one operating point, order hint
  // on, color described (24 bits), a sized SEQUENCE_HEADER OBU. 89 fixed bits (the trailing one included) plus
  // the frame size fields (4 + 4 + width + height) and the tier bit above level 3.3: 108/108/110/112 bits (14
  // bytes) at 360p/480p/720p/1080p, 114 (15 bytes) at 2160p, so a 20-byte record at the first four and a 21-byte
  // one at 4K - the counts pad1 refused as "avcC 20"/"21". seq_force_screen_content_tools is f(1) (AV1 5.5.1):
  // the tools chosen and the tools disabled are the same two bits, and every spelling of them parses to the
  // record's level.
  {
    struct Shape { uint32_t width, height, level, bytes; };
    for (const Shape &s : {Shape{640, 360, 0, 20}, Shape{854, 480, 4, 20}, Shape{1280, 720, 5, 20}, Shape{1920, 1080, 8, 20}, Shape{3840, 2160, 12, 21}}) {
      // chosen; disabled (SVT-AV1 --scm 0, YouTube's natural video); forced on with the MVs chosen; forced on with
      // the MVs forced off; forced on with the MVs forced on.
      for (unsigned variant = 0; variant < 5; ++variant) {
        Seq q;
        q.width = s.width; q.height = s.height; q.level = s.level;
        q.chooseSc = variant == 0; q.forceSc = variant >= 2; q.chooseImv = variant == 0 || variant == 2; q.forceImv = variant == 4;
        for (uint32_t orderHintBits = 0; orderHintBits < 9; ++orderHintBits) {
          q.orderHint = orderHintBits < 8;
          const std::vector<uint8_t> record = seqRecord(q);
          codec::Config c2;
          if (variant < 2 && q.orderHint) CHECK(record.size() == s.bytes);
          CHECK(parses(record, c2) && c2.av1.level == s.level && c2.av1.profile == 0 && c2.av1.bitDepth == 8 && !c2.av1.tier);
        }
      }
    }
  }
  // The writer and the parser read the same bits: one field moved and the record is refused for that field.
  { Seq q; q.dirtyPadding = true; CHECK(!std::strcmp(reasonOf(seqRecord(q)), "seq-trailing")); }
  { Seq q; q.profileLie = true; CHECK(!std::strcmp(reasonOf(seqRecord(q)), "seq-profile")); }
  { Seq q; q.high = true; CHECK(!std::strcmp(reasonOf(seqRecord(q)), "seq-bitdepth")); }      // a lying header: 10-bit
  { Seq q; CHECK(!std::strcmp(reasonOf(av1Record(0, obuEx(1, sequenceHeader(q)), 0x4c)), "seq-bitdepth")); } // lying 8-bit header vs 10-bit record
  { Seq q; q.high = true; const auto r = av1Record(0, obuEx(1, sequenceHeader(q)), 0x4c); codec::Config c10;
    CHECK(!*reasonOf(r) && parses(r, c10) && c10.av1.bitDepth == 10 && c10.depth == 10 &&
          c10.av1.pixelFormat() == cc("xf20") && c10.pixelFormat() == cc("xf20")); }
  { Seq q; q.mono = true; CHECK(!std::strcmp(reasonOf(seqRecord(q)), "seq-mono")); }
  { Seq q; q.level = 4; CHECK(!std::strcmp(reasonOf(av1Record(5, obuEx(1, sequenceHeader(q)))), "seq-level")); }
  { Seq q; q.transfer = 13; q.matrix = 0; CHECK(!std::strcmp(reasonOf(seqRecord(q)), "seq-srgb")); }   // sRGB identity
  { Seq q; q.primaries = 9; q.transfer = 16; q.matrix = 9; CHECK(!*reasonOf(seqRecord(q))); }         // BT.2020 PQ
  // The OBU shapes around the sequence header, each admitted: an open OBU without its size field (the last one),
  // an extension header with its reserved bits set, the OBU reserved bit, a temporal delimiter, metadata and
  // padding OBUs beside the header or alone, sized reserved OBU types, a repeated header that agrees.
  {
    const std::vector<uint8_t> payload = sequenceHeader(Seq{});
    const std::vector<uint8_t> open = obuEx(1, payload, false);
    codec::Config cfg;
    std::vector<uint8_t> r = av1Record(0, open);
    CHECK(parses(r, cfg) && r.size() == 5 + payload.size());
    r = av1Record(0, obuEx(1, payload, true, false, 0, true));      CHECK(parses(r, cfg));   // the OBU reserved bit
    r = av1Record(0, obuEx(1, payload, true, true, 7));             CHECK(parses(r, cfg));   // extension, reserved 7
    r = av1Record(0, obuEx(1, payload, false, true, 0x07));         CHECK(parses(r, cfg));   // open, with extension
    r = av1Record(0, join({obuEx(2, {}), obuEx(1, payload), obuEx(5, {1, 2, 3}), obuEx(15, {0, 0}), obuEx(9, {1}), obuEx(0, {})}));
    CHECK(parses(r, cfg));
    r = av1Record(0, join({obuEx(1, payload), obuEx(1, payload)})); CHECK(parses(r, cfg));   // repeated, agreeing
    for (const auto &alone : {obuEx(5, {1, 2, 3}), obuEx(15, {0}), std::vector<uint8_t>{0x78}, obuEx(2, {}), obuEx(9, {1}), obuEx(0, {})}) {
      r = av1Record(0, alone);
      CHECK(parses(r, cfg));                                                                   // metadata, padding, TD, reserved
    }
  }
  // Still refused, with the branch named: a null or oversized record, marker/version, the header's policy fields
  // (profile, tier, bit depth or chroma, level), a frame or tile OBU in the tail, the forbidden bit, a leb128 cut
  // short or overflowing, an OBU size past the end or short of its payload, an unsized reserved type (the
  // trailing garbage byte), a header that ends early, a second header that disagrees, trailing garbage after an
  // open header.
  {
    codec::Config into;
    CHECK(!codec::parseAv1(nullptr, 4, into) && !codec::parseAv1(nullptr, 0, into));
    { std::vector<uint8_t> big(4 + av1::kMaxConfigObus + 1, 0x12); big[0] = 0x81; big[1] = 0; big[2] = 0x0c;
      CHECK(!parses(big, into) && !std::strcmp(reasonOf(big), "bounds"));
      big.pop_back(); CHECK(!parses(big, into) && std::strcmp(reasonOf(big), "bounds")); }   // 4100: inside the bound
    { auto r = seqRecord(Seq{}); r[0] = 0x01; CHECK(!std::strcmp(reasonOf(r), "marker-version")); }
    { auto r = seqRecord(Seq{}); r[0] = 0x82; CHECK(!std::strcmp(reasonOf(r), "marker-version")); }
    { auto r = seqRecord(Seq{}); r[1] = 0x20; CHECK(!std::strcmp(reasonOf(r), "profile")); }
    { auto r = seqRecord(Seq{}); r[1] = 0x1f; CHECK(!std::strcmp(reasonOf(r), "seq-level")); }
    { Seq q; q.level = 18; CHECK(!std::strcmp(reasonOf(seqRecord(q)), "level")); }
    { auto r = seqRecord(Seq{}); r[2] = 0x80; CHECK(!std::strcmp(reasonOf(r), "tier")); }
    { auto r = seqRecord(Seq{}); r[2] = 0x40; CHECK(!std::strcmp(reasonOf(r), "bitdepth-or-chroma")); }
    { auto r = seqRecord(Seq{}); r[2] = 0x20; CHECK(!std::strcmp(reasonOf(r), "bitdepth-or-chroma")); }
    { auto r = seqRecord(Seq{}); r[2] = 0x0a; CHECK(!std::strcmp(reasonOf(r), "bitdepth-or-chroma")); }
    { auto r = seqRecord(Seq{.high = true}); r[2] = 0x6c; CHECK(!std::strcmp(reasonOf(r), "bitdepth-or-chroma")); } // twelve_bit 4:2:0
    { auto r = seqRecord(Seq{.high = true}); r[2] = 0x2c; CHECK(!std::strcmp(reasonOf(r), "bitdepth-or-chroma")); } // twelve_bit alone
    { auto r = seqRecord(Seq{.high = true}); r[2] = 0x5c; CHECK(!std::strcmp(reasonOf(r), "bitdepth-or-chroma")); } // 10-bit mono 4:2:0
    { auto r = seqRecord(Seq{}); r[2] = 0x1c; CHECK(!std::strcmp(reasonOf(r), "bitdepth-or-chroma")); }             // 8-bit mono 4:2:0
    { auto r = seqRecord(Seq{.high = true}); r[2] = 0x44; CHECK(!std::strcmp(reasonOf(r), "bitdepth-or-chroma")); } // 10-bit 4:2:2
    { auto r = seqRecord(Seq{.high = true}); r[2] = 0x48; CHECK(!std::strcmp(reasonOf(r), "bitdepth-or-chroma")); } // 10-bit subsY=0
    { const std::vector<uint8_t> payload = sequenceHeader(Seq{});
      for (uint32_t type : {3u, 4u, 6u, 7u, 8u}) { const auto r = av1Record(0, join({obuEx(1, payload), obuEx(type, {1})}));
        CHECK(!std::strcmp(reasonOf(r), "obu-frame-in-config")); } }
    { auto r = seqRecord(Seq{}); r[4] = 0x80; CHECK(!std::strcmp(reasonOf(r), "obu-forbidden")); }
    { auto r = seqRecord(Seq{}); r[5] = 0xff; CHECK(!std::strcmp(reasonOf(r), "obu-size")); }             // size past the end
    { auto r = seqRecord(Seq{}); r[5] = uint8_t(r[5] - 1); CHECK(!parses(r, into)); }                     // short of its payload
    { auto r = seqRecord(Seq{}); r[4] = 0x08; CHECK(!parses(r, into)); }                                 // sizeless: the size byte shifts the header
    { const auto r = av1Record(0, {0x0a, 0x80}); CHECK(!std::strcmp(reasonOf(r), "obu-bounds")); }        // leb128 cut short
    { const auto r = av1Record(0, {0x0a, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0});
      CHECK(!std::strcmp(reasonOf(r), "obu-size-leb128")); }
    { const auto r = av1Record(0, obuEx(1, {})); CHECK(!std::strcmp(reasonOf(r), "seq-empty")); }
    { const auto r = av1Record(0, join({obuEx(1, sequenceHeader(Seq{})), obuEx(1, sequenceHeader(Seq{.level = 3}))}));
      CHECK(!std::strcmp(reasonOf(r), "seq-level")); }
    { auto r = seqRecord(Seq{}); r.push_back(0x00); CHECK(!std::strcmp(reasonOf(r), "obu-type")); }
    { auto r = seqRecord(Seq{}); r.push_back(0x48); CHECK(!std::strcmp(reasonOf(r), "obu-type")); }   // reserved type, unsized
    { auto r = seqRecord(Seq{}); r.push_back(0x02); CHECK(!std::strcmp(reasonOf(r), "obu-bounds")); }
    { auto r = av1Record(0, join({obuEx(1, sequenceHeader(Seq{}), false), {0x12, 0x00}})); CHECK(!std::strcmp(reasonOf(r), "seq-trailing")); }
    { Seq q; q.timing = true; q.model = true; const std::vector<uint8_t> whole = sequenceHeader(q);   // a well-formed OBU
      const auto r = av1Record(0, obuEx(1, std::vector<uint8_t>(whole.begin(), whole.begin() + 20)));  // whose header ends early
      CHECK(!std::strcmp(reasonOf(r), "seq-eof")); }
    // Every cut of the 20-byte record from its first tail byte on, on exact-size buffers: refused, and under the
    // sanitizers nothing is read past the cut.
    { const auto r = seqRecord(Seq{});
      CHECK(r.size() == 20);
      for (uint32_t n = 5; n < r.size(); ++n) {
        const std::unique_ptr<uint8_t[]> cut(new uint8_t[n]);
        std::memcpy(cut.get(), r.data(), n);
        codec::Config c3;
        CHECK(!codec::parseAv1(cut.get(), n, c3));
      }
      for (uint32_t n = 0; n < 4; ++n) { codec::Config c3; CHECK(!codec::parseAv1(r.data(), n, c3)); }
    }
  }
  // normalize copies the validated temporal unit verbatim.
  CHECK(codec::normalized(keyTu.data(), uint32_t(keyTu.size()), a, &pic));
  std::vector<uint8_t> out(keyTu.size() + 8);
  CHECK(codec::normalize(keyTu.data(), uint32_t(keyTu.size()), out.data(), uint32_t(out.size()), a, true) == keyTu.size() &&
    !memcmp(out.data(), keyTu.data(), keyTu.size()));
  CHECK(!codec::normalize(keyTu.data(), uint32_t(keyTu.size()), out.data(), 4, a, true));
  // The sequence header's optional parts (AV1 5.5.1, 5.5.3-5.5.5), read in the specification's order:
  // decoder_model_info() is 47 bits (5 + 32 + 5 + 5) - AV1 has no poc_threshold. Timing info with the
  // equal-picture interval, the decoder model, the operating point's decoder operands (32-bit buffer delays)
  // and the initial display delay: each combination is a header the record admits.
  {
    codec::Config cfg;
    for (unsigned mask = 0; mask < 16; ++mask) {
      Seq q;
      q.level = 8; q.width = 1920; q.height = 1080; q.timing = true;
      q.equal = mask & 1; q.model = mask & 2; q.forThisOp = mask & 4; q.delay = mask & 8;
      const auto r = seqRecord(q);
      CHECK(parses(r, cfg) && cfg.av1.level == 8 && cfg.av1.chromaSamplePosition == 0);
    }
    // A wide disp_pt_offset, and the uvlc's 32 leading zeros (the all-ones value, no value bits).
    for (uint32_t offset : {0u, 1u, 1080u, 0xffffffffu}) { Seq q; q.timing = true; q.dispOffset = offset; CHECK(parses(seqRecord(q), cfg)); }
    // Longer than the old 128-byte bound: 32 operating points, each with the decoder model's operands.
    { Seq q; q.level = 8; q.width = 1920; q.height = 1080; q.timing = true; q.model = true; q.ops = 31; q.opLevel = 8;
      const std::vector<uint8_t> whole = sequenceHeader(q);
      const auto r = seqRecord(q);
      CHECK(whole.size() > 128 && r.size() < 4 + av1::kMaxConfigObus && parses(r, cfg) && cfg.av1.level == 8); }
    // Several operating points: the tier bit follows each point's own level; the record's level is point 0's.
    for (uint32_t ops : {1u, 2u, 31u}) for (uint32_t other : {0u, 7u, 8u, 13u, 31u}) {
      Seq q; q.level = 8; q.ops = ops; q.opLevel = other;
      CHECK(parses(seqRecord(q), cfg) && cfg.av1.level == 8);
      Seq low; low.ops = ops; low.opLevel = other;          // point 0 at 2.0: no tier bit there
      CHECK(parses(seqRecord(low), cfg) && cfg.av1.level == 0);
    }
    // The reduced still-picture header: seq_level_idx[0] follows the flag and none of the rest does.
    { Seq q; q.reduced = true; CHECK(parses(seqRecord(q), cfg) && cfg.av1.level == 0);
      Seq five; five.reduced = true; five.level = 5; CHECK(parses(seqRecord(five), cfg) && cfg.av1.level == 5);
      CHECK(!std::strcmp(reasonOf(av1Record(4, obuEx(1, sequenceHeader(five)))), "seq-level")); }
    // Frame id numbers present, the order hint off, the color description absent.
    { Seq q; q.frameId = true; CHECK(parses(seqRecord(q), cfg)); }
    { Seq q; q.orderHint = false; CHECK(parses(seqRecord(q), cfg)); }
    { Seq q; q.color = false; CHECK(parses(seqRecord(q), cfg)); }
  }
  // The VT contract's av1C path. Chrome's 640x360 dsta, the message pad1 refused (bytes 136, extensions 50,
  // atoms 46, the terminal zero, avcC 20), is admitted and the report reads as its V5b line did.
  {
    const auto record = seqRecord(Seq{});
    const auto request = dstaMessage(640, 360, record);
    vtcontract::FormatReport report;
    codec::Config config;
    CHECK(vtcontract::formatRequest(request.data(), uint32_t(request.size()), report, &config) &&
          !std::strcmp(report.decision, "accept") && report.bytes == 136 && report.declared == 136 && report.extensionBytes == 50 &&
          report.atomBytes == 46 && report.terminalZero && report.avcBytes == 20 && !report.av1Reason && config.av1.level == 0 &&
          config.s.width == 640 && config.s.height == 360 && codec::nativeAdmitted(config));
    // The tools-disabled spelling at 4K: a 21-byte record, admitted under the wide reservation, declined by the
    // envelope (not by the record) without it.
    Seq off; off.chooseSc = 0; off.forceSc = 0; off.level = 12; off.width = 3840; off.height = 2160;
    const auto four = seqRecord(off);
    CHECK(four.size() == 21);
    const auto wide = dstaMessage(3840, 2160, four);
    CHECK(vtcontract::formatRequest(wide.data(), uint32_t(wide.size()), report, &config, true) && !std::strcmp(report.decision, "accept") && config.av1.level == 12);
    CHECK(!vtcontract::formatRequest(wide.data(), uint32_t(wide.size()), report, &config, false) &&
          !std::strcmp(report.decision, "av1-native-envelope") && report.declinedEnvelope && !report.av1Reason);
    // Main 10-bit 4:2:0 records are now admitted into the existing P010 (x420) lane: both kAv1C1080Ten (previously
    // refused as bitdepth-or-chroma) and the live Chrome YouTube 640x360 10-bit record (20 bytes, level 4, byte2 0x4c).
    const std::vector<uint8_t> ten(kAv1C1080Ten, kAv1C1080Ten + sizeof kAv1C1080Ten);
    const auto hdr = dstaMessage(1920, 1080, ten);
    vtcontract::Av1Refusal refused;
    CHECK(vtcontract::formatRequest(hdr.data(), uint32_t(hdr.size()), report, &config) && !std::strcmp(report.decision, "accept") &&
          !report.av1Reason && !report.av1Config && report.avcBytes == 18 && config.av1.level == 8 && config.av1.bitDepth == 10 &&
          config.depth == 10 && config.av1.pixelFormat() == cc("x420") && config.pixelFormat() == cc("x420") &&
          config.valid() && codec::nativeAdmitted(config) &&
          !vtcontract::av1RefusalOf(hdr.data(), uint32_t(hdr.size()), report, refused));
    CHECK(codec::accessUnit(keyTu.data(), uint32_t(keyTu.size()), config, &pic) && pic.idr && pic.reference);
    const auto dcanTen = dstaMessage(1920, 1080, ten, cc("dcan"));
    CHECK(vtcontract::formatRequest(dcanTen.data(), uint32_t(dcanTen.size()), report, &config) && !report.av1Config &&
          !vtcontract::av1RefusalOf(dcanTen.data(), uint32_t(dcanTen.size()), report, refused));
    // Live Chrome YouTube AV1 Main 10-bit 4:2:0 640x360 record (20 bytes: 81044c00 0a0e00000024c4ff6736be3424402410).
    const std::vector<uint8_t> liveTen = {
      0x81, 0x04, 0x4c, 0x00, 0x0a, 0x0e, 0x00, 0x00, 0x00, 0x24,
      0xc4, 0xff, 0x67, 0x36, 0xbe, 0x34, 0x24, 0x40, 0x24, 0x10,
    };
    const auto liveReq = dstaMessage(640, 360, liveTen);
    codec::Config liveCfg;
    CHECK(vtcontract::formatRequest(liveReq.data(), uint32_t(liveReq.size()), report, &liveCfg) &&
          !std::strcmp(report.decision, "accept") && report.bytes == 136 && report.avcBytes == 20 && !report.av1Reason &&
          !report.av1Config && liveCfg.av1.profile == 0 && liveCfg.av1.level == 4 && liveCfg.av1.bitDepth == 10 &&
          liveCfg.depth == 10 && !liveCfg.av1.tier && liveCfg.av1.valid() && liveCfg.valid() &&
          liveCfg.av1.pixelFormat() == cc("x420") && liveCfg.pixelFormat() == cc("x420") &&
          liveCfg.s.width == 640 && liveCfg.s.height == 360 && codec::nativeAdmitted(liveCfg));
    CHECK(codec::accessUnit(keyTu.data(), uint32_t(keyTu.size()), liveCfg, &pic) && pic.idr && pic.reference);
    // The ten-bit VT layout and x420 surface path for av01 (640x360, 1080p, 4K, 8K) and 8-bit control unchanged.
    struct Dim { uint32_t w, h, cw, ch; };
    for (const Dim &d : {Dim{640, 360, 640, 384}, Dim{1920, 1080, 1920, 1088}, Dim{3840, 2160, 3840, 2176},
                         Dim{7680, 4320, 7680, 4352}, Dim{8192, 4352, 8192, 4352}}) {
      const uint32_t w = d.w, h = d.h, cw = d.cw, ch = d.ch;
      for (const bool isTen : {false, true}) {
        session::Av1Geometry ag;
        CHECK(ag.configure(cw, ch, isTen ? 10 : 8));
        native::Layout l;
        l.width = w; l.height = h; l.codedWidth = ag.width; l.codedHeight = ag.height;
        l.stride = ag.stride; l.scanlines = ag.scanlines; l.yOffset = 0; l.uvOffset = ag.uvOffset;
        l.bytes = ag.raw; l.codec = cc("av01"); l.bitdepth = isTen ? 10 : 8; l.format = cc(isTen ? "x420" : "420v");
        CHECK(vtcontract::layout(l, l.bytes) && !vtcontract::layout(l, l.bytes - 1));
        if (isTen) {
          native::Layout wrongFmt = l; wrongFmt.format = cc("420v"); CHECK(!vtcontract::layout(wrongFmt, wrongFmt.bytes));
          native::Layout avcTen = l; avcTen.codec = cc("avc1"); CHECK(!vtcontract::layout(avcTen, avcTen.bytes));
        }
        const uint64_t row = uint64_t(w) * (isTen ? 2 : 1);
        vtcontract::Surface s;
        s.base = 0x1000; s.id = 9; s.format = cc(isTen ? "x420" : "420v"); s.planes = 2;
        s.plane[0] = {w, h, 0, row, 0}; s.plane[1] = {w / 2, h / 2, row * h, row, 0};
        s.size = row * h * 3 / 2;
        CHECK(vtcontract::surface(s, w, h, cc(isTen ? "x420" : "420v")));
        CHECK(!vtcontract::surface(s, w, h, cc(isTen ? "420v" : "x420")));
      }
    }
    // 10-bit dfrm fdsc agrees with the 10-bit session and refuses an 8-bit record as a format change.
    {
      const auto body10 = av1Fdsc(640, 360, {namedEntry("av1C", cc("datv"), dataPlist(liveTen))});
      vtwire::Atom fdsc10{cc("fdsc"), body10.data(), uint32_t(body10.size())};
      codec::Config incoming10;
      CHECK(vtcontract::sampleFormat(fdsc10, liveCfg, incoming10) && incoming10.same(liveCfg) &&
            incoming10.depth == 10 && incoming10.av1.bitDepth == 10);
      const auto body8 = av1Fdsc(640, 360, {namedEntry("av1C", cc("datv"), dataPlist(record))});
      vtwire::Atom fdsc8{cc("fdsc"), body8.data(), uint32_t(body8.size())};
      CHECK(!vtcontract::sampleFormat(fdsc8, liveCfg, incoming10));
    }
    // A 12-bit record, still a bitdepth-or-chroma policy refusal for the refused-av1C line: decision av1C-configuration,
    // the branch named in the report, and the line's pure half showing the record's bytes.
    std::vector<uint8_t> twelve(kAv1C1080Ten, kAv1C1080Ten + sizeof kAv1C1080Ten);
    twelve[2] = 0x6c;   // high_bitdepth + twelve_bit + 4:2:0
    const auto refusedDsta = dstaMessage(1920, 1080, twelve);
    CHECK(!vtcontract::formatRequest(refusedDsta.data(), uint32_t(refusedDsta.size()), report, &config) &&
          !std::strcmp(report.decision, "av1C-configuration") && !std::strcmp(report.av1Reason, "bitdepth-or-chroma") &&
          report.avcBytes == 18 && report.av1ConfigBytes == 18 &&
          report.av1Config == refusedDsta.data() + vtwire::HeaderBytes + 16 + 94);   // the record, in the caller's message
    // The line is a refused dsta's alone: the same record asked by a dcan, or admitted by a dsta, earns none.
    CHECK(vtcontract::av1RefusalOf(refusedDsta.data(), uint32_t(refusedDsta.size()), report, refused) &&
          !std::strcmp(refused.reason, "bitdepth-or-chroma"));
    const auto dcan = dstaMessage(1920, 1080, twelve, cc("dcan"));
    CHECK(!vtcontract::formatRequest(dcan.data(), uint32_t(dcan.size()), report, &config) && report.av1Config &&
          !vtcontract::av1RefusalOf(dcan.data(), uint32_t(dcan.size()), report, refused));
    CHECK(vtcontract::formatRequest(request.data(), uint32_t(request.size()), report, &config) && !report.av1Config &&
          !vtcontract::av1RefusalOf(request.data(), uint32_t(request.size()), report, refused));
    vtcontract::av1Refusal(twelve.data(), uint32_t(twelve.size()), refused, reasonOf(twelve));
    CHECK(refused.bytes == 18 && refused.shown == 18 && !std::strcmp(refused.reason, "bitdepth-or-chroma") &&
          !std::strcmp(refused.hex, "81086c000a0c02000042955dfe1b805f0808"));
    // Bounded to a long record's first 64 bytes; the length is still the record's.
    std::vector<uint8_t> longRecord = {0x81, 0, 0x0c, 0};
    longRecord.insert(longRecord.end(), 96, 0xab);
    vtcontract::av1Refusal(longRecord.data(), uint32_t(longRecord.size()), refused, reasonOf(longRecord));
    CHECK(refused.bytes == 100 && refused.shown == vtcontract::kAv1RefusalBytes && std::strlen(refused.hex) == 128 &&
          !std::strncmp(refused.hex, "81000c00abababab", 16) && !std::strcmp(refused.reason, "obu-forbidden"));
    vtcontract::av1Refusal(nullptr, 0, refused, reasonOf({}));
    CHECK(refused.bytes == 0 && refused.shown == 0 && !refused.hex[0] && !std::strcmp(refused.reason, "bounds"));
    // A dfrm fdsc: SampleDescriptionExtensionAtoms with the av1C and, after it, a colr entry. The av1C parses
    // into a candidate, so the trailing entry no longer zeroes the incoming config's level and chroma position
    // (it used to fail as a format change). By name or by position, the trailing entry before or after, the av1C
    // alone: all the same config, level 8 and position 2 to tell a clobber apart from a match.
    const codec::Config active = admitted(8, 640, 360, 2);
    const std::vector<uint8_t> record8 = av1Record(8, obuEx(1, sequenceHeader(Seq{.level = 8})), 0x0e);
    const std::vector<uint8_t> colr = {0x6e, 0x63, 0x6c, 0x63, 0, 1, 0, 1, 0, 1}, junk = {1, 2, 3, 4};
    const std::vector<std::vector<std::vector<uint8_t>>> shapes = {
      {namedEntry("av1C", cc("datv"), dataPlist(record8)), namedEntry("colr", cc("datv"), dataPlist(colr))},
      {namedEntry("colr", cc("datv"), dataPlist(colr)), namedEntry("av1C", cc("datv"), dataPlist(record8))},
      {indexedEntry(106, cc("datv"), dataPlist(record8)), indexedEntry(107, cc("datv"), dataPlist(junk))},
      {namedEntry("av1C", cc("datv"), dataPlist(record8))},
      {namedEntry("clli", cc("datv"), dataPlist(record8)), namedEntry("av1C", cc("datv"), dataPlist(record))}};
    for (unsigned i = 0; i < shapes.size(); ++i) {
      const auto body = av1Fdsc(640, 360, shapes[i]);
      vtwire::Atom fdsc{cc("fdsc"), body.data(), uint32_t(body.size())};
      codec::Config incoming;
      const bool ok = vtcontract::sampleFormat(fdsc, active, incoming);
      CHECK(ok == (i != 4));   // the last shape's av1C is level 0: a format change against the level-8 session
      if (i != 4) CHECK(incoming.same(active) && incoming.av1.level == 8 && incoming.av1.chromaSamplePosition == 2 &&
                        incoming.av1.width == 640 && incoming.av1.height == 360);
    }
    // Two entries named av1C, and two parseable ones by position: ambiguous, refused. So is an avcC entry beside
    // the av1C (the dictionary's slot 105): the protected-or-codec-mismatch policy, unchanged.
    for (const auto &entries : std::vector<std::vector<std::vector<uint8_t>>>{
        {namedEntry("av1C", cc("datv"), dataPlist(record8)), namedEntry("av1C", cc("datv"), dataPlist(record8))},
        {indexedEntry(106, cc("datv"), dataPlist(record8)), indexedEntry(107, cc("datv"), dataPlist(record8))},
        {indexedEntry(106, cc("datv"), dataPlist(record8)), indexedEntry(105, cc("datv"), dataPlist(junk))}}) {
      const auto body = av1Fdsc(640, 360, entries);
      vtwire::Atom fdsc{cc("fdsc"), body.data(), uint32_t(body.size())};
      codec::Config incoming;
      CHECK(!vtcontract::sampleFormat(fdsc, active, incoming));
    }
    // No av1C among the entries: not this codec's format.
    { const auto body = av1Fdsc(640, 360, {namedEntry("colr", cc("datv"), dataPlist(colr))});
      vtwire::Atom fdsc{cc("fdsc"), body.data(), uint32_t(body.size())};
      codec::Config incoming;
      CHECK(!vtcontract::sampleFormat(fdsc, active, incoming)); }
  }
  std::printf("av1 admission: %s (%u checks, %u failures)\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures ? 1 : 0;
}
