// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Which avcC records the decoder accepts (docs/drivers/video.md, section 16): records built field by field, each through the
// format request, then an IDR and a P picture through the sample path, compared with an Annex-B stream built here. The refused
// ones carry their word. Truncated and damaged records are read inside exact-size heap blocks under the sanitizers.
// c++ -std=c++20 -O1 -Wall -Wextra -Werror -I .. -I ../vt -I ../../include avc_config_host.cpp -o /tmp/avc_config_host && /tmp/avc_config_host
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "../vt/PianoVideoVTContract.h"
#include "../VideoBuffers.h"
using namespace pianovideo;
using Bytes = std::vector<uint8_t>;
static int failures = 0;
static unsigned checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { std::printf("FAIL line %d (%s): %s\n", __LINE__, current.c_str(), #x); ++failures; } } while (0)
static std::string current = "-";

struct Writer {
  Bytes data; unsigned bit = 0;
  void put(uint64_t value, unsigned n) {
    while (n--) { if (!bit) data.push_back(0); data.back() |= uint8_t(((value >> n) & 1) << (7 - bit)); bit = (bit + 1) & 7; }
  }
  void ue(uint64_t v) { ++v; unsigned n = 0; for (auto x = v; x; x >>= 1) ++n; put(0, n - 1); put(v, n); }
  void se(int64_t v) { ue(v > 0 ? uint64_t(2 * v - 1) : uint64_t(-2 * v)); }
  void end() { put(1, 1); while (bit) put(0, 1); }
  Bytes nal(uint8_t header) const {
    Bytes out{header}; unsigned zeros = 0;
    for (uint8_t b : data) { if (zeros >= 2 && b <= 3) { out.push_back(3); zeros = 0; } out.push_back(b); zeros = b ? 0 : zeros + 1; }
    return out;
  }
};
struct Sps {
  unsigned profile = 100, compat = 0, level = 40, id = 0, chroma = 1, depth = 0, lossless = 0, lists = 0;
  uint64_t frameNum = 0; unsigned poc = 0, cycle = 0, deltaZero = 0, refs = 4, gaps = 0, mbw = 120, mbh = 68, progressive = 1;
  bool crop = true; uint64_t left = 0, right = 0, top = 0, bottom = 4;
  bool vui = true; int aspect = 1; unsigned sarW = 0, sarH = 0; bool signal = true; unsigned full = 0; int chromaLoc = -1;
  bool timing = true; uint32_t tick = 1, scale = 60; unsigned fixed = 1; int hrd = -1; uint64_t rate = 1000; bool vclHrd = false;
  bool restriction = true; unsigned mv = 11, reorder = 2, dpb = 4; unsigned cut = 0, zeros = 0; Bytes tail, raw;   // raw: bytes without emulation prevention
  Bytes nal() const {
    Writer w; w.put(profile, 8); w.put(compat, 8); w.put(level, 8); w.ue(id);
    if (profile == 100 || profile == 110) {
      w.ue(chroma); w.ue(depth); w.ue(depth); w.put(lossless, 1); w.put(lists != 0, 1);
      if (lists) for (unsigned i = 0; i < 8; ++i) { w.put(i < lists, 1); if (i < lists) { w.se(-4); for (unsigned k = 1; k < (i < 6 ? 16u : 64u); ++k) w.se(k & 1 ? 1 : 0); } }
    }
    w.ue(frameNum); w.ue(poc);
    if (!poc) w.ue(2);
    if (poc == 1) { w.put(deltaZero, 1); w.se(-2147483647); w.se(3); w.ue(cycle); for (unsigned i = 0; i < cycle && cycle < 256; ++i) w.se(int(i & 1)); }
    w.ue(refs); w.put(gaps, 1); w.ue(mbw - 1); w.ue(mbh - 1); w.put(progressive, 1); if (!progressive) w.put(0, 1); w.put(1, 1);
    w.put(crop, 1); if (crop) { w.ue(left); w.ue(right); w.ue(top); w.ue(bottom); }
    w.put(vui, 1);
    if (vui) {
      w.put(aspect >= 0, 1); if (aspect >= 0) { w.put(unsigned(aspect), 8); if (aspect == 255) { w.put(sarW, 16); w.put(sarH, 16); } }
      w.put(0, 1);
      w.put(signal, 1); if (signal) { w.put(5, 3); w.put(full, 1); w.put(1, 1); w.put(1, 8); w.put(1, 8); w.put(1, 8); }
      w.put(chromaLoc >= 0, 1); if (chromaLoc >= 0) { w.ue(unsigned(chromaLoc)); w.ue(unsigned(chromaLoc)); }
      w.put(timing, 1); if (timing) { w.put(tick, 32); w.put(scale, 32); w.put(fixed, 1); }
      for (bool present : {hrd >= 0, hrd >= 0 && vclHrd}) {
        w.put(present, 1); if (!present) continue;
        w.ue(unsigned(hrd)); w.put(1, 4); w.put(0, 4);
        for (int i = 0; i <= hrd && i < 40; ++i) { w.ue(rate); w.ue(rate); w.put(0, 1); }
        w.put(23, 5); w.put(23, 5); w.put(23, 5); w.put(24, 5);
      }
      if (hrd >= 0) w.put(0, 1);
      w.put(1, 1);
      w.put(restriction, 1); if (restriction) { w.put(1, 1); w.ue(2); w.ue(1); w.ue(mv); w.ue(mv); w.ue(reorder); w.ue(dpb); }
    }
    w.end(); w.data.insert(w.data.end(), tail.begin(), tail.end());
    Bytes out = w.nal(0x67); out.resize(out.size() - cut); out.insert(out.end(), raw.begin(), raw.end()); out.insert(out.end(), zeros, 0); return out;
  }
};
struct Pps {
  unsigned id = 0, sps = 0, cabac = 1, bottomPoc = 0, groups = 0, refs0 = 0, refs1 = 0, weighted = 0, bipred = 0; int qp = 0;
  unsigned redundant = 0; bool eight = true; int second = -2; unsigned zeros = 0, cut = 0, pad = 0;
  Bytes nal() const {
    Writer w; w.ue(id); w.ue(sps); w.put(cabac, 1); w.put(bottomPoc, 1); w.ue(groups); w.ue(refs0); w.ue(refs1); w.put(weighted, 1); w.put(bipred, 2);
    w.se(qp); w.se(0); w.se(-2); w.put(1, 1); w.put(0, 1); w.put(redundant, 1);
    if (eight) { w.put(1, 1); w.put(0, 1); w.se(second); }
    w.end(); w.data.insert(w.data.end(), pad, 0xff);
    Bytes out = w.nal(0x68); out.resize(out.size() - cut); out.insert(out.end(), zeros, 0); return out;
  }
};
struct Case {
  const char *name;
  bool now;                     // accepted
  const char *word = nullptr;   // the refusal's
  std::vector<Sps> sps = {Sps{}};
  std::vector<Pps> pps = {Pps{}};
  unsigned lengthSize = 4, use = 0;                 // use: the PPS the pictures name
  uint8_t byte4 = 0xfc, byte5 = 0xe0, version = 1;
  int profile = -1, compat = -1, level = -1;        // the record's own copies, when they differ
  Bytes tail = {0xfd, 0xf8, 0xf8, 0};
  uint32_t width = 0, height = 0;                   // the container's, when they differ
  uint32_t format = 0x34323076;
  const char *decision = nullptr;                   // refused after the record was parsed
  int colrFull = -1;
};
static Bytes record(const Case &c) {
  const Bytes first = c.sps.empty() ? Bytes{0x67, 100, 0, 40} : c.sps[0].nal();
  Bytes out{c.version, uint8_t(c.profile < 0 ? first[1] : c.profile), uint8_t(c.compat < 0 ? first[2] : c.compat),
            uint8_t(c.level < 0 ? first[3] : c.level), uint8_t(c.byte4 | (c.lengthSize - 1)), uint8_t(c.byte5 | c.sps.size())};
  const auto add = [&](const Bytes &n) { out.push_back(uint8_t(n.size() >> 8)); out.push_back(uint8_t(n.size())); out.insert(out.end(), n.begin(), n.end()); };
  for (const auto &s : c.sps) add(s.nal());
  out.push_back(uint8_t(c.pps.size()));
  for (const auto &p : c.pps) add(p.nal());
  out.insert(out.end(), c.tail.begin(), c.tail.end());
  return out;
}
static Bytes atom(uint32_t type, const Bytes &body) {
  Bytes out(8); vtwire::put32(out.data(), uint32_t(8 + body.size())); vtwire::put32(out.data() + 4, type);
  out.insert(out.end(), body.begin(), body.end()); return out;
}
static Bytes request(uint32_t type, const Bytes &avcc, uint32_t width, uint32_t height, int colrFull = -1) {
  Bytes ext = atom(vtwire::cc("avcC"), avcc);
  if (colrFull >= 0) { const Bytes c = atom(vtwire::cc("colr"), {'n', 'c', 'l', 'x', 0, 1, 0, 1, 0, 1, uint8_t(colrFull << 7)}); ext.insert(ext.end(), c.begin(), c.end()); }
  Bytes out(vtwire::HeaderBytes + 16 + 86); uint8_t uuid[16] = {};
  vtwire::Writer w(out.data(), uint32_t(out.size())); w.header(type, vtwire::FlagRequest, uuid, 103);
  uint8_t *p = out.data() + vtwire::HeaderBytes;
  vtwire::put32(p, uint32_t(16 + 86 + ext.size())); vtwire::put32(p + 4, vtwire::cc("para")); vtwire::put32(p + 8, vtwire::cc(",fds")); vtwire::put32(p + 12, vtwire::cc("=fds"));
  uint8_t *d = p + 16; vtwire::put32(d, uint32_t(86 + ext.size())); vtwire::put32(d + 4, vtwire::cc("avc1"));
  d[32] = uint8_t(width >> 8); d[33] = uint8_t(width); d[34] = uint8_t(height >> 8); d[35] = uint8_t(height);
  out.insert(out.end(), ext.begin(), ext.end()); return out;
}
static Bytes slice(const Sps &s, const Pps &p, bool idr, unsigned mb, unsigned payload) {
  Writer w; w.ue(mb); w.ue(idr ? 7 : 5); w.ue(p.id); w.put(idr ? 0 : 1, unsigned(s.frameNum) + 4);
  if (idr) w.ue(0);
  if (!s.poc) { w.put(idr ? 0 : 2, 6); if (p.bottomPoc) w.se(-1); }
  if (s.poc == 1 && !s.deltaZero) { w.se(5); if (p.bottomPoc) w.se(-7); }
  for (unsigned i = 0; i < payload; ++i) w.put(0x5a, 8);
  w.end(); return w.nal(idr ? 0x65 : 0x41);
}
static void prefixed(Bytes &out, const Bytes &nal, unsigned size) {
  for (unsigned i = size; i--;) out.push_back(uint8_t(nal.size() >> (8 * i)));
  out.insert(out.end(), nal.begin(), nal.end());
}
static Bytes stripped(Bytes nal) { while (!nal.back()) nal.pop_back(); return nal; }
static void annexB(Bytes &out, const Bytes &padded) { const Bytes nal = stripped(padded); out.insert(out.end(), {0, 0, 0, 1}); out.insert(out.end(), nal.begin(), nal.end()); }

// The names this test needs that f3e70c571 does not have: there it still builds (-DAVC_CONFIG_BEFORE), and fails on every newly accepted record.
template <class Report> static const char *reasonOf(const Report &r) { if constexpr (requires { r.avcReason; }) return r.avcReason; else return nullptr; }
template <class C> static uint32_t grown(const Bytes &b, const C &c) { if constexpr (requires { annexBBytes(b.data(), uint32_t(b.size()), c); }) return annexBBytes(b.data(), uint32_t(b.size()), c); else return uint32_t(b.size()); }

static bool buffersHold(const codec::Config &c) {
  session::Layout layout;
  const unsigned pictures = (c.s.refs > c.s.maxDpb ? c.s.refs : c.s.maxDpb) + 2;
  return layout.init(c.s.codedWidth, c.s.codedHeight) && pictures <= layout.maxN() && c.s.left + c.s.width <= c.s.codedWidth &&
    c.s.top + c.s.height <= c.s.codedHeight && c.avc.spsBytes <= sizeof c.avc.sps && c.avc.ppsBytes <= sizeof c.avc.pps;
}
static void pictures(const Case &c, const codec::Config &cfg) {
  const Pps &p = c.pps[c.use]; const Sps *s = nullptr;
  for (const auto &x : c.sps) if (x.id == p.sps) s = &x;
  Bytes expected;
  const Sps *named = nullptr; for (const auto &x : c.sps) if (x.id == c.pps[0].sps) named = &x;
  annexB(expected, named->nal()); annexB(expected, c.pps[0].nal());
  for (const auto &x : c.sps) if (x.nal() != named->nal()) annexB(expected, x.nal());
  for (const auto &x : c.pps) if (x.nal() != c.pps[0].nal()) annexB(expected, x.nal());
  CHECK(expected.size() == cfg.parameterBytes());
  for (bool idr : {true, false}) {
    Bytes sample, stream = idr ? expected : Bytes{};
    std::vector<Bytes> nals;
    if (idr) nals = {{0x09, 0x10}, stripped(named->nal()), stripped(c.pps[c.use].nal())};
    const unsigned payload = c.lengthSize == 1 ? 40 : 700;
    nals.push_back(slice(*s, p, idr, 0, payload)); nals.push_back(slice(*s, p, idr, s->mbw * s->mbh / 2, payload));
    for (const auto &n : nals) { prefixed(sample, n, c.lengthSize); stream.insert(stream.end(), {0, 0, 0, 1}); stream.insert(stream.end(), n.begin(), n.end()); }
    codec::Picture picture;
    CHECK(codec::accessUnit(sample.data(), uint32_t(sample.size()), cfg, &picture) && picture.idr == idr);
    const uint32_t bytes = grown(sample, cfg.avc) + (idr ? cfg.parameterBytes() : 0);
    CHECK(bytes == stream.size());
    std::unique_ptr<uint8_t[]> out(new uint8_t[bytes]);
    CHECK(avc::writeAnnexB(sample.data(), uint32_t(sample.size()), out.get(), bytes, cfg.avc, idr) == bytes && !memcmp(out.get(), stream.data(), bytes < stream.size() ? bytes : stream.size()));
    std::unique_ptr<uint8_t[]> tight(new uint8_t[bytes - 1]);
    CHECK(!avc::writeAnnexB(sample.data(), uint32_t(sample.size()), tight.get(), bytes - 1, cfg.avc, idr));
    CHECK(codec::normalized(stream.data(), uint32_t(stream.size()), cfg));
    // The bound of one unit counts the grown unit and the parameter sets, whatever the length size.
    const uint32_t bound = grown(sample, cfg.avc) + cfg.parameterBytes();
    CHECK(codec::accessUnit(sample.data(), uint32_t(sample.size()), cfg, nullptr, bound) && !codec::accessUnit(sample.data(), uint32_t(sample.size()), cfg, nullptr, bound - 1));
    for (size_t n = 0; n < sample.size(); n += 1 + n / 16) { const Bytes cut(sample.begin(), sample.begin() + long(n)); (void)codec::accessUnit(cut.data(), uint32_t(n), cfg); }
    Bytes foreign; Pps other = p; other.qp = 9; if (idr) { prefixed(foreign, other.nal(), c.lengthSize); prefixed(foreign, nals.back(), c.lengthSize); CHECK(!codec::accessUnit(foreign.data(), uint32_t(foreign.size()), cfg)); }
    Pps absent = p; absent.id = 77; Bytes unknown; prefixed(unknown, slice(*s, absent, idr, 0, 20), c.lengthSize); CHECK(!codec::accessUnit(unknown.data(), uint32_t(unknown.size()), cfg));
  }
}
static bool parse(const Bytes &r, codec::Config &cfg) {   // an exact block: a read past the end stops the test
  std::unique_ptr<uint8_t[]> exact(new uint8_t[r.size() ? r.size() : 1]); if (!r.empty()) memcpy(exact.get(), r.data(), r.size());
  return codec::parseAvc(exact.get(), uint32_t(r.size()), cfg, true);
}
static void run(const Case &c) {
  current = c.name;
  const Bytes r = record(c); codec::Config cfg; vtcontract::FormatReport report;
  const uint32_t width = c.width ? c.width : 1920, height = c.height ? c.height : 1080;
  const Bytes start = request(vtwire::cc("dsta"), r, width, height, c.colrFull);
  const bool accepted = vtcontract::formatRequest(start.data(), uint32_t(start.size()), report, &cfg, true, true);
  const char *word = reasonOf(report);
  std::printf("AVC_CONFIG %-26s bytes %3zu %s%s%s\n", c.name, r.size(), accepted ? "accept" : report.decision, word ? " " : "", word ? word : "");
  CHECK(accepted == c.now);
  if (accepted && c.now) {
    CHECK(!word && cfg.s.width == width && cfg.s.height == height && cfg.pixelFormat() == c.format && codec::nativeAdmitted(cfg, true) && buffersHold(cfg));
    pictures(c, cfg);
  } else if (!accepted && !c.now) {
    CHECK(!strcmp(report.decision, c.decision ? c.decision : "avcC-configuration"));
    CHECK(c.decision ? !word : word && c.word && !strcmp(word, c.word));
  }
  // Every truncation inside the sets is refused; High's trailing copies may be missing or cut.
  const size_t sets = r.size() - c.tail.size();
  for (size_t n = 0; n < sets; ++n) CHECK(!parse(Bytes(r.begin(), r.begin() + long(n)), cfg));
  for (size_t n = sets; c.now && n < r.size(); ++n) CHECK(parse(Bytes(r.begin(), r.begin() + long(n)), cfg));
  // Damage: whatever is still accepted keeps to the bounds that size the buffers.
  for (size_t i = 0; i < r.size() * 8; ++i) {
    Bytes bad = r; bad[i / 8] ^= uint8_t(1u << (i % 8));
    if (!parse(bad, cfg)) continue;
    CHECK(cfg.s.codedWidth <= session::kMaxDecodeWidth && cfg.s.codedHeight <= session::kMaxDecodeHeight && cfg.s.refs <= 16 && cfg.s.maxDpb <= 16);
    if (codec::nativeAdmitted(cfg, true)) CHECK(buffersHold(cfg));
  }
}
template <class T> static T with(T v, const std::function<void(T &)> &f) { f(v); return v; }
#define S(...) with<Sps>(Sps{}, []([[maybe_unused]] Sps &s) { __VA_ARGS__; })
#define P(...) with<Pps>(Pps{}, []([[maybe_unused]] Pps &p) { __VA_ARGS__; })
#define BASE(...) with<Sps>(Sps{}, [](Sps &s) { s.profile = 66; s.compat = 0x40; __VA_ARGS__; })
#define MAIN(...) with<Sps>(Sps{}, [](Sps &s) { s.profile = 77; __VA_ARGS__; })
static const Pps kBase = P(p.cabac = 0, p.eight = false), kMain = P(p.eight = false);
static std::vector<Sps> many(unsigned n, unsigned bytes) { std::vector<Sps> v; for (unsigned i = 0; i < n; ++i) v.push_back(with<Sps>(Sps{}, [&](Sps &s) { s.id = i; s.tail = Bytes(bytes, 0xff); })); return v; }

int main() {
  const Bytes none;
  const std::vector<Case> cases = {
    // Accepted by f3e70c571 too.
    {.name = "high", .now = true},
    {.name = "baseline", .now = true, .sps = {BASE(s.compat = 0)}, .pps = {kBase}, .tail = none},
    {.name = "constrained-baseline", .now = true, .sps = {BASE()}, .pps = {kBase}, .tail = none},
    {.name = "main", .now = true, .sps = {MAIN()}, .pps = {kMain}, .tail = none},
    {.name = "high-no-extension", .now = true, .tail = none},
    {.name = "no-vui", .now = true, .sps = {S(s.vui = false)}},
    {.name = "sar-extended", .now = true, .sps = {S(s.aspect = 255, s.sarW = 4, s.sarH = 3)}},
    {.name = "hrd", .now = true, .sps = {S(s.hrd = 0, s.vclHrd = true)}},
    {.name = "poc-2", .now = true, .sps = {S(s.poc = 2, s.reorder = 0)}},
    {.name = "scaling-lists", .now = true, .sps = {S(s.lists = 8)}},
    // Newly accepted.
    {.name = "full-range", .now = true, .sps = {S(s.full = 1)}, .format = 0x34323066},
    {.name = "full-range-by-colr", .now = true, .sps = {S(s.signal = false)}, .format = 0x34323066, .colrFull = 1},
    {.name = "colr-full-sps-limited", .now = true, .colrFull = 1},
    {.name = "sar-unspecified", .now = true, .sps = {S(s.aspect = 0)}},
    {.name = "sar-reserved", .now = true, .sps = {S(s.aspect = 200)}},
    {.name = "sar-extended-zero", .now = true, .sps = {S(s.aspect = 255)}},
    {.name = "chroma-loc-reserved", .now = true, .sps = {S(s.chromaLoc = 6)}},
    {.name = "timing-zero", .now = true, .sps = {S(s.tick = 0, s.scale = 0)}},
    {.name = "hrd-100-mbit", .now = true, .sps = {S(s.hrd = 0, s.rate = 6250000)}},
    {.name = "hrd-largest-ue", .now = true, .sps = {S(s.hrd = 3, s.rate = 0xfffffffeull)}},
    {.name = "mv-length-above-16", .now = true, .sps = {S(s.mv = 20)}},
    {.name = "dpb-below-refs", .now = true, .sps = {S(s.dpb = 1, s.reorder = 0)}},
    {.name = "reorder-above-dpb", .now = true, .sps = {S(s.dpb = 4, s.reorder = 6)}},
    {.name = "gaps-in-frame-num", .now = true, .sps = {S(s.gaps = 1)}},
    {.name = "reserved-constraint-bits", .now = true, .sps = {S(s.compat = 3)}},
    {.name = "poc-1", .now = true, .sps = {S(s.poc = 1, s.cycle = 2)}},
    {.name = "poc-1-bottom-delta", .now = true, .sps = {S(s.poc = 1, s.cycle = 255, s.vui = false)}, .pps = {P(p.bottomPoc = 1)}},
    {.name = "poc-1-always-zero", .now = true, .sps = {S(s.poc = 1, s.deltaZero = 1)}},
    {.name = "sps-tail", .now = true, .sps = {S(s.tail = {0x55, 0xaa})}},
    {.name = "sps-trailing-zeros", .now = true, .sps = {S(s.zeros = 4)}},
    {.name = "pps-trailing-zeros", .now = true, .pps = {P(p.zeros = 3)}},
    {.name = "pps-refs-32", .now = true, .pps = {P(p.refs0 = 31, p.refs1 = 4)}},
    {.name = "main-pps-high-tail", .now = true, .sps = {MAIN()}, .tail = none},
    {.name = "main-with-extension", .now = true, .sps = {MAIN()}, .pps = {kMain}},
    {.name = "extension-reserved-zero", .now = true, .tail = {0x01, 0, 0, 0}},
    {.name = "extension-with-sps-ext", .now = true, .tail = {0xfd, 0xf8, 0xf8, 1, 0, 2, 0x6d, 0x80}},
    {.name = "length-1", .now = true, .lengthSize = 1},
    {.name = "length-2", .now = true, .lengthSize = 2},
    {.name = "reserved-bits-zero", .now = true, .byte4 = 0, .byte5 = 0},
    {.name = "record-profile-differs", .now = true, .profile = 77},
    {.name = "record-compat-differs", .now = true, .compat = 0x40},
    {.name = "record-level-differs", .now = true, .level = 31},
    {.name = "level-1b", .now = true, .sps = {S(s.level = 9, s.mbw = 11, s.mbh = 9, s.crop = false, s.refs = 1, s.dpb = 1, s.reorder = 1)}, .width = 176, .height = 144},
    {.name = "refs-16-spec-limit", .now = false, .sps = {S(s.mbw = 40, s.mbh = 30, s.crop = false, s.refs = 16, s.dpb = 16, s.level = 41)}, .width = 640, .height = 480, .decision = "avc-native-envelope"},
    {.name = "refs-9-720p", .now = true, .sps = {S(s.mbw = 80, s.mbh = 45, s.crop = false, s.refs = 9, s.dpb = 9, s.level = 41)}, .width = 1280, .height = 720},
    {.name = "refs-9-720p-no-vui", .now = true, .sps = {S(s.mbw = 80, s.mbh = 45, s.crop = false, s.refs = 9, s.vui = false, s.level = 41)}, .width = 1280, .height = 720},
    {.name = "refs-14-buffer-limit", .now = true, .sps = {S(s.mbw = 40, s.mbh = 30, s.crop = false, s.refs = 14, s.dpb = 14, s.level = 41)}, .width = 640, .height = 480},
    {.name = "dpb-12", .now = true, .sps = {S(s.level = 51, s.dpb = 12, s.reorder = 5)}},
    {.name = "portrait-1080x1920", .now = true, .sps = {S(s.mbw = 68, s.mbh = 120, s.right = 4, s.bottom = 0)}, .width = 1080, .height = 1920},
    {.name = "sps-1088-container-1080", .now = true, .sps = {S(s.crop = false)}},
    {.name = "two-pps", .now = true, .pps = {P(), P(p.id = 1, p.bottomPoc = 1, p.cabac = 0)}, .use = 1},
    {.name = "two-pps-first-used", .now = true, .pps = {P(p.id = 3), P(p.id = 255)}},
    {.name = "two-sps", .now = true, .sps = {S(), S(s.id = 1, s.frameNum = 5, s.refs = 2)}, .pps = {P(), P(p.id = 1, p.sps = 1)}, .use = 1},
    {.name = "second-sps-first", .now = true, .sps = {S(s.id = 4), S(s.id = 1, s.frameNum = 5)}, .pps = {P(p.sps = 1), P(p.id = 1, p.sps = 4)}, .use = 1},
    {.name = "same-sets-repeated", .now = true, .sps = {S(), S()}, .pps = {P(), P()}},
    // Refused: the record.
    {.name = "version-0", .now = false, .word = "record-version", .version = 0},
    {.name = "no-sps", .now = false, .word = "no-sps", .sps = {}},
    {.name = "no-pps", .now = false, .word = "no-pps", .pps = {}, .tail = none},
    {.name = "sps-id-twice", .now = false, .word = "sps-id-twice", .sps = {S(), S(s.refs = 2)}},
    {.name = "pps-id-twice", .now = false, .word = "pps-id-twice", .pps = {P(), P(p.qp = 1)}},
    {.name = "pps-id-twice-further", .now = false, .word = "pps-id-twice", .pps = {P(), P(p.id = 1), P(p.id = 1, p.qp = 1)}},
    {.name = "two-sizes", .now = false, .word = "sps-differ", .sps = {S(), S(s.id = 1, s.mbw = 80, s.mbh = 45, s.crop = false)}, .pps = {P(), P(p.id = 1, p.sps = 1)}},
    {.name = "two-levels", .now = false, .word = "sps-differ", .sps = {S(), S(s.id = 1, s.level = 41)}},
    {.name = "sets-above-storage", .now = false, .word = "sets-size", .sps = many(5, 110)},
    // Refused: the SPS.
    {.name = "sps-257-bytes", .now = false, .word = "sps-size", .sps = {S(s.tail = Bytes(240, 0xff))}},
    {.name = "sps-start-code", .now = false, .word = "sps-nal", .sps = {S(s.raw = {0, 0, 1, 0x65})}},
    {.name = "extended", .now = false, .word = "sps-profile", .sps = {S(s.profile = 88)}},
    {.name = "high-10", .now = false, .word = "sps-profile", .sps = {S(s.profile = 110)}},
    {.name = "level-7", .now = false, .word = "sps-level", .sps = {S(s.level = 70)}},
    {.name = "level-4.3", .now = false, .word = "sps-level", .sps = {S(s.level = 43)}},
    {.name = "sps-id-32", .now = false, .word = "sps-id", .sps = {S(s.id = 32)}, .pps = {P(p.sps = 32)}},
    {.name = "chroma-422", .now = false, .word = "sps-chroma", .sps = {S(s.chroma = 2)}},
    {.name = "depth-10", .now = false, .word = "sps-depth", .sps = {S(s.depth = 2)}},
    {.name = "lossless", .now = false, .word = "sps-lossless", .sps = {S(s.lossless = 1)}},
    {.name = "frame-num-17-bits", .now = false, .word = "sps-frame-num", .sps = {S(s.frameNum = 13)}},
    {.name = "frame-num-wraps", .now = false, .word = "sps-frame-num", .sps = {S(s.frameNum = 0xfffffffeull)}},
    {.name = "poc-3", .now = false, .word = "sps-poc", .sps = {S(s.poc = 3)}},
    {.name = "poc-1-cycle-256", .now = false, .word = "sps-poc", .sps = {S(s.poc = 1, s.cycle = 256)}},
    {.name = "refs-17", .now = false, .word = "sps-refs", .sps = {S(s.refs = 17)}},
    {.name = "too-wide", .now = false, .word = "sps-size-limit", .sps = {S(s.mbw = 513)}},
    {.name = "too-small", .now = false, .word = "sps-size-limit", .sps = {S(s.mbw = 5, s.mbh = 5, s.crop = false)}},
    {.name = "interlaced", .now = false, .word = "sps-interlaced", .sps = {S(s.progressive = 0, s.mbh = 34, s.bottom = 2)}},
    {.name = "crop-all", .now = false, .word = "sps-crop", .sps = {S(s.left = 480, s.right = 480)}},
    {.name = "crop-wraps", .now = false, .word = "sps-crop", .sps = {S(s.right = 0x80000000ull)}},
    {.name = "hrd-33", .now = false, .word = "sps-hrd", .sps = {S(s.hrd = 32)}},
    {.name = "dpb-17", .now = false, .word = "sps-dpb", .sps = {S(s.dpb = 17)}},
    {.name = "sps-cut", .now = false, .word = "sps-truncated", .sps = {S(s.cut = 3)}},
    // Refused: the PPS.
    {.name = "pps-257-bytes", .now = false, .word = "pps-size", .pps = {P(p.pad = 260)}},
    {.name = "pps-names-no-sps", .now = false, .word = "pps-without-sps", .pps = {P(p.sps = 1)}},
    {.name = "second-pps-names-no-sps", .now = false, .word = "pps-without-sps", .pps = {P(), P(p.id = 1, p.sps = 9)}},
    {.name = "pps-id-256", .now = false, .word = "pps-id", .pps = {P(p.id = 256)}},
    {.name = "baseline-cabac", .now = false, .word = "pps-baseline", .sps = {BASE()}, .pps = {kMain}, .tail = none},
    {.name = "baseline-weighted", .now = false, .word = "pps-baseline", .sps = {BASE()}, .pps = {P(p.cabac = 0, p.eight = false, p.weighted = 1)}, .tail = none},
    {.name = "slice-groups", .now = false, .word = "pps-slice-groups", .pps = {P(p.groups = 1)}},
    {.name = "pps-refs-33", .now = false, .word = "pps-refs", .pps = {P(p.refs0 = 32)}},
    {.name = "bipred-3", .now = false, .word = "pps-bipred", .pps = {P(p.bipred = 3)}},
    {.name = "qp-range", .now = false, .word = "pps-qp", .pps = {P(p.qp = 30)}},
    {.name = "second-chroma-range", .now = false, .word = "pps-qp", .pps = {P(p.second = 13)}},
    {.name = "redundant-slices", .now = false, .word = "pps-redundant-slices", .pps = {P(p.redundant = 1)}},
    {.name = "pps-cut", .now = false, .word = "pps-truncated", .pps = {P(p.cut = 2)}},
    // Refused: the container's size and the envelope.
    {.name = "container-larger", .now = false, .word = "container-size", .height = 1088},
    {.name = "refs-9-480p-no-vui", .now = false, .sps = {S(s.mbw = 40, s.mbh = 30, s.crop = false, s.refs = 9, s.vui = false, s.level = 41)}, .width = 640, .height = 480, .decision = "avc-native-envelope"},
    {.name = "portrait-dpb-9", .now = false, .sps = {S(s.mbw = 68, s.mbh = 120, s.right = 4, s.bottom = 0, s.dpb = 9, s.level = 51)}, .width = 1080, .height = 1920, .decision = "avc-native-envelope"},
  };
  unsigned accepted = 0;
  for (const auto &c : cases) { run(c); accepted += c.now; }
  current = "surface";
  // Full-range pictures leave under 420f, AVC only; the layout and the surface are otherwise the 420v ones.
  native::Layout l; l.width = 1920; l.height = 1080; l.codedWidth = l.stride = 1920; l.codedHeight = l.scanlines = 1088;
  l.uvOffset = 1920 * 1088; l.bytes = 1920 * 1088 * 3 / 2; l.codec = vtwire::cc("avc1");
  vtcontract::Surface surface; surface.base = 0x1000; surface.id = 1; surface.planes = 2; surface.size = 1920 * 1080 * 3 / 2;
  surface.plane[0] = {1920, 1080, 0, 1920, 0}; surface.plane[1] = {960, 540, 1920 * 1080, 1920, 0};
  for (uint32_t format : {vtwire::cc("420v"), vtwire::cc("420f")}) {
    l.format = surface.format = format;
    CHECK(vtcontract::layout(l, l.bytes) && !vtcontract::layout(l, l.bytes - 1) && vtcontract::surface(surface, 1920, 1080, format));
    CHECK(!vtcontract::surface(surface, 1920, 1080, format ^ ('v' ^ 'f')));
  }
  l.codec = vtwire::cc("hvc1"); CHECK(!vtcontract::layout(l, l.bytes));
  current = "refusal";
#ifndef AVC_CONFIG_BEFORE   // set to build against f3e70c571, which has no word and no bytes to check
  {
    // The bytes of a refused record: dsta only, 64 a line, at most 128.
    for (size_t size : {size_t(50), size_t(64), size_t(65), size_t(128), size_t(300)}) {
      Bytes r(size); for (size_t i = 0; i < size; ++i) r[i] = uint8_t(i * 7);
      vtcontract::FormatReport report; vtcontract::AvcRefusalLine line; std::string hex, expected; unsigned lines = 0;
      const Bytes start = request(vtwire::cc("dsta"), r, 1920, 1080), can = request(vtwire::cc("dcan"), r, 1920, 1080);
      CHECK(!vtcontract::formatRequest(can.data(), uint32_t(can.size()), report) && !vtcontract::avcRefusalOf(can.data(), uint32_t(can.size()), report));
      CHECK(!vtcontract::formatRequest(start.data(), uint32_t(start.size()), report) && vtcontract::avcRefusalOf(start.data(), uint32_t(start.size()), report));
      CHECK(report.avcBytes == size && !strcmp(report.avcReason, "record-version"));
      for (uint32_t at = 0; vtcontract::avcRefusal(report.avcConfig, report.avcBytes, at, line); at += vtcontract::kAvcRefusalLine) { hex += line.hex; ++lines; }
      for (size_t i = 0; i < size && i < 128; ++i) { char t[3]; std::snprintf(t, 3, "%02x", r[i]); expected += t; }
      CHECK(hex == expected && lines == (size <= 64 ? 1u : 2u));
    }
    const Bytes good = request(vtwire::cc("dsta"), record(cases[0]), 1920, 1080); vtcontract::FormatReport report;
    CHECK(vtcontract::formatRequest(good.data(), uint32_t(good.size()), report) && !vtcontract::avcRefusalOf(good.data(), uint32_t(good.size()), report));
  }
#endif
  std::printf("AVC_CONFIG_%s cases %zu accepted %u refused %zu checks %u\n", failures ? "FAIL" : "PASS", cases.size(), accepted, cases.size() - accepted, checks);
  return failures != 0;
}
