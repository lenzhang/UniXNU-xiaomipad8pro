// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Bounded progressive 8-bit 4:2:0 AVC admission. It refuses what the decoder cannot do (fields, other chroma or depth, FMO), what
// cannot be parsed, and what the DMA buffers cannot hold; metadata the decoder does not use is read over. Every refusal of
// config() has a short word (docs/drivers/video.md, section 16). Which geometry and DPB a session may use is
// codec::nativeAdmitted's; this parser validates geometry, parameter sets and picture identity before any caller bytes can reach
// the Iris DMA buffers.
#pragma once
#include "../VideoGeometry.h"
#include <stdint.h>
#include <string.h>
namespace pianovideo { namespace avc {
constexpr uint32_t kAuNarrow = 1u << 20, kAuWide = 4u << 20;   // Native VT callers use kAuWide.
constexpr uint32_t MaxAu = kAuNarrow, MaxParameter = 256;
struct Bits {
  const uint8_t *p; uint32_t n, byte = 0, bit = 0, zeros = 0; bool good = true;
  uint32_t read(unsigned count) {
    if (count > 32) { good = false; return 0; }
    uint32_t v = 0;
    for (unsigned i = 0; i < count; ++i) {
      if (!bit && byte < n && zeros >= 2 && p[byte] == 3) { ++byte; zeros = 0; }
      if (byte >= n) { good = false; return 0; }
      v = (v << 1) | ((p[byte] >> (7 - bit)) & 1);
      if (++bit == 8) { zeros = p[byte] ? 0 : zeros + 1; ++byte; bit = 0; }
    }
    return v;
  }
  uint32_t ue() {
    unsigned k = 0;
    while (good && !read(1)) if (++k > 31) { good = false; return 0; }   // every ue(v) of the specification: to 2^32 - 2
    return good ? (1u << k) - 1 + read(k) : 0;
  }
  int32_t se() { uint32_t v = ue(); return (v & 1) ? int32_t((v + 1) / 2) : -int32_t(v / 2); }
  bool end() {
    if (!good || read(1) != 1) return false;
    while (bit) if (read(1)) return false;
    return good && byte == n;
  }
};
// Validate EBSP separately: forbidden start codes and invalid emulation bytes
// cannot be hidden from the length-delimited AU walker.
inline bool ebsp(const uint8_t *p, uint32_t n, bool allowTerminalEscape = false) {
  if (!p || n < 2 || (p[0] & 0x80)) return false;
  unsigned zeros = 0;
  for (uint32_t i = 1; i < n; ++i) {
    if (zeros >= 2) {
      if (p[i] < 3) return false;
      if (p[i] == 3) {
        // H.264 7.4.1.1 permits a terminal escape after cabac_zero_word.
        if (i + 1 == n) return allowTerminalEscape;
        if (p[i + 1] > 3) return false;
        zeros = 0; continue;
      }
    }
    zeros = p[i] ? 0 : zeros + 1;
  }
  return true;
}
struct Sps {
  uint32_t id = 0, profile = 0, level = 0, constraints = 0, refs = 0, pocType = 0, frameBits = 0, pocBits = 0;
  uint32_t maxReorder = 0, maxDpb = 0;
  uint32_t timeScale = 0, fixedTick = 0;
  bool restricted = false; // VUI bitstream_restriction present: maxDpb is the stream's max_dec_frame_buffering, at least refs
  bool rangeStated = false; // video_signal_type present: the stream itself says full or limited range
  uint32_t vuiAt = 0;      // the bits before the VUI: all that decodes a sample
  bool deltaZero = false;  // POC type 1: delta_pic_order_always_zero_flag, no delta in the slice headers
  uint32_t codedWidth = 0, codedHeight = 0, width = 0, height = 0;
  uint32_t left = 0, top = 0, right = 0, bottom = 0;
  uint32_t color = 0x14000003; // unspecified video signal, limited-range
  // A higher fixed clock; a stream without one counts as 30 pictures a second (codec::kDefaultFps).
  bool faster(const Sps &v) const {
    const uint64_t num = fixedTick ? timeScale : 60, den = fixedTick ? fixedTick : 1;
    const uint64_t otherNum = v.fixedTick ? v.timeScale : 60, otherDen = v.fixedTick ? v.fixedTick : 1;
    return num * otherDen > otherNum * den;
  }
  uint32_t macroblocks() const { return (codedWidth / 16) * (codedHeight / 16); }
};
struct Pps { uint32_t id = 0, spsId = 0; bool bottomPoc = false, entropy = false; };
// Parameter-set scaling lists are syntax, not a host pixel operation. Parse
// them completely so transform8x8/scaling presence cannot shift picture fields.
inline bool scaling(Bits &b, unsigned count) {
  int last = 8, next = 8;
  for (unsigned i = 0; i < count; ++i) {
    if (next) { const int delta = b.se(); if (!b.good || delta < -128 || delta > 127) return false; next = (last + delta + 256) % 256; }
    if (next) last = next;
  }
  return b.good;
}
inline bool hrd(Bits &b) {
  const uint32_t count = b.ue(); if (!b.good || count > 31) return false;
  b.read(4); b.read(4);
  for (uint32_t i = 0; i <= count; ++i) { b.ue(); b.ue(); b.read(1); }
  b.read(5); b.read(5); b.read(5); b.read(5); return b.good;
}
// The syntax bounds: 1920x1080 (120x68 macroblocks), level 4.2; wide: 4096x2160 (256x136), 5.2. kEightK is the decoder syntax
// bound. kWide also bounds the encoder contract.
struct Limits { uint32_t mbWidth, mbHeight, width, height, level; };
constexpr Limits kNarrow{120, 68, 1920, 1080, 42}, kWide{256, 136, 4096, 2160, 52}, kEightK{session::kMaxDecodeWidth / 16, session::kMaxDecodeHeight / 16, session::kMaxDecodeWidth,
  session::kMaxDecodeHeight, 62};
constexpr uint32_t kMaxDpb = 16;   // H.264 A.3.1: MaxDpbFrames is never above 16
constexpr uint32_t kFullRange = 1u << 25, kSignalType = 1u << 29;   // Sps::color, the HFI colour word
// why: the word for a refusal, for the log. A read past the end is named as that, whatever value it was read for.
inline bool sps(const uint8_t *p, uint32_t n, Sps &s, const Limits &limits, const char **why = nullptr) {
  const auto word = [why](const char *w) { if (why) *why = w; return false; };
  if (n > MaxParameter) return word("sps-size");
  if (!ebsp(p, n) || (p[0] & 31) != 7) return word("sps-nal");
  Bits b{p + 1, n - 1}; s = Sps{};
  const auto no = [&](const char *w) { return word(b.good ? w : "sps-truncated"); };
  s.profile = b.read(8); s.constraints = b.read(8); s.level = b.read(8); s.id = b.ue();
  if (s.profile != 66 && s.profile != 77 && s.profile != 100) return no("sps-profile");
  if (!s.level || s.level > limits.level) return no("sps-level");
  if (s.id > 31) return no("sps-id");
  if (s.profile == 100) {
    if (b.ue() != 1) return no("sps-chroma");
    if (b.ue() != 0 || b.ue() != 0) return no("sps-depth");
    if (b.read(1)) return no("sps-lossless");
    if (b.read(1)) for (unsigned i = 0; i < 8; ++i) if (b.read(1) && !scaling(b, i < 6 ? 16 : 64)) return no("sps-scaling");
  }
  // Bound each value before arithmetic: ue(v) reaches 2^32 - 2.
  s.frameBits = b.ue(); if (s.frameBits > 12) return no("sps-frame-num");
  s.frameBits += 4;
  s.pocType = b.ue(); if (s.pocType > 2) return no("sps-poc");
  if (!s.pocType) { s.pocBits = b.ue(); if (s.pocBits > 12) return no("sps-poc"); s.pocBits += 4; }
  if (s.pocType == 1) {
    s.deltaZero = b.read(1); b.se(); b.se();
    const uint32_t cycle = b.ue(); if (cycle > 255) return no("sps-poc");
    for (uint32_t i = 0; i < cycle; ++i) b.se();
  }
  s.refs = b.ue(); if (s.refs > kMaxDpb) return no("sps-refs");
  b.read(1); // gaps_in_frame_num_value_allowed_flag: the decoder's
  const uint32_t mbw = b.ue(), mbh = b.ue();
  if (!b.good || mbw >= limits.mbWidth || mbh >= limits.mbHeight) return no("sps-size-limit");
  if (!b.read(1)) return no("sps-interlaced");
  s.codedWidth = (mbw + 1) * 16; s.codedHeight = (mbh + 1) * 16;
  b.read(1); // direct_8x8_inference_flag
  if (b.read(1)) {
    s.left = b.ue(); s.right = b.ue(); s.top = b.ue(); s.bottom = b.ue();
    if (s.left >= s.codedWidth / 2 || s.right >= s.codedWidth / 2 || s.top >= s.codedHeight / 2 || s.bottom >= s.codedHeight / 2) return no("sps-crop");
    s.left *= 2; s.right *= 2; s.top *= 2; s.bottom *= 2;
  }
  if (!b.good || s.left + s.right >= s.codedWidth || s.top + s.bottom >= s.codedHeight) return no("sps-crop");
  s.width = s.codedWidth - s.left - s.right; s.height = s.codedHeight - s.top - s.bottom;
  if (s.width < 96 || s.height < 96 || s.width > limits.width || s.height > limits.height) return no("sps-size-limit");
  s.maxReorder = s.pocType == 2 ? 0 : s.refs; s.maxDpb = s.refs;
  s.vuiAt = b.byte * 8 + b.bit;
  if (b.read(1)) {
    if (b.read(1) && b.read(8) == 255) b.read(32);   // the aspect ratio is the container's and the client's, whatever its value
    if (b.read(1)) b.read(1);
    if (b.read(1)) {
      const uint32_t format=b.read(3), fullRange=b.read(1);
      const bool description=b.read(1);uint32_t primaries=0,transfer=0,matrix=3;
      if(description){primaries=b.read(8);transfer=b.read(8);matrix=b.read(8);}
      s.color=matrix|(transfer<<8)|(primaries<<16)|(uint32_t(description)<<24)|(fullRange?kFullRange:0)|(format<<26)|kSignalType;
      s.rangeStated=true;
    }
    if (b.read(1)) { b.ue(); b.ue(); }   // chroma sample location
    if (b.read(1)) {
      const uint32_t tick = b.read(32), scale = b.read(32);
      const bool fixed = b.read(1);
      if (tick && scale) { s.timeScale = scale; if (fixed) s.fixedTick = tick; }   // else no clock, as without timing_info
    }
    const bool nalHrd = b.read(1); if (nalHrd && !hrd(b)) return no("sps-hrd");
    const bool vclHrd = b.read(1); if (vclHrd && !hrd(b)) return no("sps-hrd");
    if (nalHrd || vclHrd) b.read(1);
    b.read(1);
    if (b.read(1)) {
      b.read(1); b.ue(); b.ue(); b.ue(); b.ue();
      s.maxReorder = b.ue(); s.maxDpb = b.ue(); s.restricted = true;
      if (s.maxDpb > kMaxDpb) return no("sps-dpb");
      if (s.maxDpb < s.refs) s.maxDpb = s.refs;   // the larger one sizes the DPB
      if (s.maxReorder > s.maxDpb) s.maxReorder = s.maxDpb;
    }
  }
  return b.good || no("sps-truncated");   // what follows the last field is not read
}
inline bool sps(const uint8_t *p, uint32_t n, Sps &s, uint32_t maxLevel = 42) {
  Limits limits = kNarrow; limits.level = maxLevel; return sps(p, n, s, limits);
}
inline bool pps(const uint8_t *p, uint32_t n, const Sps &s, Pps &v, const char **why = nullptr) {
  const auto word = [why](const char *w) { if (why) *why = w; return false; };
  if (n > MaxParameter) return word("pps-size");
  if (!ebsp(p, n) || (p[0] & 31) != 8) return word("pps-nal");
  Bits b{p + 1, n - 1}; v = Pps{};
  const auto no = [&](const char *w) { return word(b.good ? w : "pps-truncated"); };
  v.id = b.ue(); v.spsId = b.ue(); v.entropy = b.read(1); v.bottomPoc = b.read(1);
  if (v.id > 255) return no("pps-id");
  if (v.spsId != s.id) return no("pps-without-sps");
  if (s.profile == 66 && v.entropy) return no("pps-baseline");
  if (b.ue() != 0) return no("pps-slice-groups");   // no FMO
  if (b.ue() > 31 || b.ue() > 31) return no("pps-refs");
  const bool weighted = b.read(1); const uint32_t bipred = b.read(2);
  if (bipred > 2) return no("pps-bipred");
  if (s.profile == 66 && (weighted || bipred)) return no("pps-baseline");
  const int qp = b.se(), qs = b.se(), chroma = b.se();
  if (qp < -26 || qp > 25 || qs < -26 || qs > 25 || chroma < -12 || chroma > 12) return no("pps-qp");
  b.read(1); b.read(1); if (b.read(1)) return no("pps-redundant-slices");
  if (!b.good) return no("pps-truncated");
  Bits tail = b;
  if (tail.end() || s.profile != 100) return true;   // only High has the 8x8 fields; a Baseline or Main tail is not read
  const bool transform8 = b.read(1);
  if (b.read(1)) for (unsigned i = 0; i < (transform8 ? 8u : 6u); ++i)
    if (b.read(1) && !scaling(b, i < 6 ? 16 : 64)) return no("pps-scaling");
  const int secondChroma = b.se();
  return (b.good && secondChroma >= -12 && secondChroma <= 12) || no("pps-qp");
}
// Zero bytes after a NAL are Annex-B padding (trailing_zero_8bits), left over by some muxers.
inline uint32_t trimmed(const uint8_t *p, uint32_t n) { while (n > 1 && !p[n - 1]) --n; return n; }
// After a slice there may be cabac_zero_words too, 00 00 03 each (7.3.2.8, 7.4.1). No other NAL ends in these bytes.
inline uint32_t unpadded(const uint8_t *p, uint32_t n) {
  for (n = trimmed(p, n); n > 3 && p[n - 1] == 3 && !p[n - 2] && !p[n - 3];) n = trimmed(p, n - 3);
  return n;
}
struct Config {
  uint8_t sps[MaxParameter] = {}, pps[MaxParameter] = {};
  uint32_t spsBytes = 0, ppsBytes = 0;
  Sps s; Pps p;   // the first PPS and the SPS it names; s.refs, maxDpb, maxReorder and the clock are the largest of all the SPSs
  uint32_t pocType = 0;
  uint32_t lengthSize = 4;   // bytes of a sample's NAL length
  // Every further parameter set: a four-byte length and the NAL, the SPSs before the PPSs.
  static constexpr uint32_t MaxMore = 512;
  uint32_t moreBytes = 0, moreSets = 0;
  uint8_t more[MaxMore] = {};
  // Gen2 uses the V4L2 enumeration: Baseline0, ConstrainedBaseline1,
  // Main2 (UniXNU-sheng QcomIrisSession.h at the UPSTREAM reference pin).
  uint32_t hfiProfile() const { return s.profile == 100 ? 4 : s.profile == 77 ? 2 : 0; }
  uint32_t hfiLevel() const {
    switch (s.level) { case 9: return 1; case 10: return 0; case 11: return (s.constraints & 0x10) ? 1 : 2; case 12: return 3; case 13: return 4;
      case 20: return 5; case 21: return 6; case 22: return 7; case 30: return 8; case 31: return 9; case 32: return 10; case 40: return 11; case 41: return 12; case 42: return 13;
      case 50: return 14; case 51: return 15; case 52: return 16; case 60: return 17; case 61: return 18; case 62: return 19; default: return UINT32_MAX; } // V4L2 order, as HFI_PROP_LEVEL
  }
  bool valid() const { return spsBytes && ppsBytes; }
  bool same(const Config &v) const { return valid() && v.valid() && spsBytes == v.spsBytes && ppsBytes == v.ppsBytes &&
    lengthSize == v.lengthSize && moreBytes == v.moreBytes &&
    !memcmp(sps, v.sps, spsBytes) && !memcmp(pps, v.pps, ppsBytes) && !memcmp(more, v.more, moreBytes); }
  uint32_t parameterBytes() const { return 8 + spsBytes + ppsBytes + moreBytes; }   // as Annex B: four bytes and the NAL, each
  static uint32_t length(const uint8_t *p, unsigned size) { uint32_t v = 0; while (size--) v = v << 8 | *p++; return v; }
  bool add(const uint8_t *nal, uint32_t n) {
    if (n > MaxMore - 4 || moreBytes > MaxMore - 4 - n) return false;
    uint8_t *at = more + moreBytes;
    at[0] = at[1] = 0; at[2] = uint8_t(n >> 8); at[3] = uint8_t(n);
    memcpy(at + 4, nal, n); moreBytes += 4 + n; ++moreSets;
    return true;
  }
  // The further parameter set of NAL type `kind` with this id, or null.
  const uint8_t *find(unsigned kind, uint32_t id, uint32_t &n) const {
    for (uint32_t at = 0; at < moreBytes; at += 4 + n) {
      const uint8_t *nal = more + at + 4;
      n = length(more + at, 4);
      Bits b{nal + 1, n - 1};
      if (kind == 7) b.read(24);
      if ((nal[0] & 31u) == kind && b.ue() == id && b.good) return nal;
    }
    return nullptr;
  }
  // An in-band parameter set is the same as one of the record's.
  bool has(const uint8_t *nal, uint32_t n) const {
    n = trimmed(nal, n);
    if ((n == spsBytes && !memcmp(nal, sps, n)) || (n == ppsBytes && !memcmp(nal, pps, n))) return true;
    for (uint32_t at = 0, size; at < moreBytes; at += 4 + size) {
      size = length(more + at, 4);
      if (n == size && !memcmp(nal, more + at + 4, n)) return true;
    }
    return false;
  }
  // The slice syntax of a PPS that is not the first: its own flags and its SPS's bit counts.
  __attribute__((noinline)) bool select(uint32_t id, Sps &active, Pps &v) const {
    uint32_t n = 0;
    const uint8_t *nal = find(8, id, n);
    if (!nal) return false;
    Bits b{nal + 1, n - 1};
    b.ue(); const uint32_t spsId = b.ue();
    if (spsId == s.id) active = s;
    else { uint32_t m = 0; const uint8_t *set = find(7, spsId, m); if (!set || !avc::sps(set, m, active, kEightK)) return false; }
    return avc::pps(nal, n, active, v);
  }
  // What becomes of a sample's NAL unit. Refuse: the picture would be wrong, or cannot be read.
  enum class Use : uint8_t { Refuse, Drop, Forward };
  Use use(const uint8_t *nal, uint32_t n, bool have) const {
    switch (nal[0] & 31) {
      case 1: case 5: return Use::Forward;            // read by slice()
      case 2: case 3: case 4: return Use::Refuse;     // data partitions: Extended profile
      case 6: return !have && ebsp(nal, n) ? Use::Forward : Use::Drop;
      case 7: case 8: {
        if (has(nal, n)) return have ? Use::Drop : Use::Forward;
        const Use changed = changedSet(nal, n);
        return have && changed == Use::Forward ? Use::Refuse : changed;
      }
      case 9: return !have && n == 2 && ebsp(nal, n) && (nal[1] & 0x10) && !(nal[1] & 15) ? Use::Forward : Use::Drop;
      // Ends of sequence and stream, filler, SPS extension, prefix and other layers' or views' units, auxiliary pictures, reserved
      // and unspecified types: a decoder of these profiles ignores them. Not copied, so the firmware does not meet them.
      default: return Use::Drop;
    }
  }
  // A set that is not one of the record's. One of a new id is not needed: a slice that names it is refused. A PPS with a known id
  // is the firmware's to apply, as long as slice() reads the headers as before. An SPS with a known id may differ in its VUI only:
  // the record's stays in force. Any other SPS can change the size or the DPB, for which the session has its buffers already.
  __attribute__((noinline)) Use changedSet(const uint8_t *nal, uint32_t n) const {
    const bool isSps = (nal[0] & 31) == 7;
    Bits b{nal + 1, n - 1};
    if (isSps) b.read(24);
    const uint32_t id = b.ue();
    if (!b.good) return Use::Refuse;
    uint32_t size = spsBytes;
    Sps was;
    if (!isSps) {
      Pps old = p, now;
      was = s;
      if (id != p.id && !find(8, id, size)) return Use::Drop;
      if (id != p.id && !select(id, was, old)) return Use::Refuse;
      return avc::pps(nal, n, was, now) && now.bottomPoc == old.bottomPoc ? Use::Forward : Use::Refuse;
    }
    const uint8_t *known = id == s.id ? sps : find(7, id, size);
    if (!known) return Use::Drop;
    Sps now;
    if (!avc::sps(nal, n, now, kEightK) || !avc::sps(known, size, was, kEightK) || now.vuiAt != was.vuiAt) return Use::Refuse;
    const uint32_t whole = 1 + now.vuiAt / 8, rest = now.vuiAt % 8;
    if (memcmp(nal + 1, known + 1, whole - 1) || (rest && (nal[whole] ^ known[whole]) >> (8 - rest))) return Use::Refuse;
    return now.restricted && (now.maxDpb > was.maxDpb || now.maxReorder > was.maxReorder) ? Use::Refuse : Use::Drop;
  }
};
// AVCDecoderConfigurationRecord (ISO/IEC 14496-15). The SPS and PPS are the truth: the record's copies of profile, compatibility
// and level, its reserved bits and what follows the last PPS (High's chroma/depth copies, SPS extensions) are not compared.
inline bool config(const uint8_t *p, uint32_t n, Config &c, const Limits &limits = kNarrow, const char **why = nullptr) {
  c = Config{};
  const auto no = [why](const char *w) { if (why) *why = w; return false; };
  if (!p || n < 7) return no("record-short");
  if (p[0] != 1) return no("record-version");
  struct Set { uint32_t at, n; } sets[31];
  uint32_t at = 6;
  // One length-prefixed set inside the record.
  const auto next = [&](Set &set) {
    if (n - at < 2) return false;
    const uint32_t size = Config::length(p + at, 2); at += 2;
    if (!size || size > n - at) return false;
    set = {at, trimmed(p + at, size)}; at += size;
    return true;
  };
  const unsigned count = p[5] & 31;
  if (!count) return no("no-sps");
  for (unsigned i = 0; i < count; ++i) if (!next(sets[i])) return no("record-short");
  if (at == n) return no("record-short");
  const unsigned ppsCount = p[at++];
  if (!ppsCount) return no("no-pps");
  const uint32_t ppsAt = at;
  Set first;
  if (!next(first)) return no("record-short");
  Bits names{p + first.at + 1, first.n - 1};
  names.ue(); const uint32_t wanted = names.ue();
  Sps other;
  uint32_t ids = 0;
  for (unsigned i = 0; i < count && !c.spsBytes; ++i) {
    if (!sps(p + sets[i].at, sets[i].n, other, limits, why)) return false;
    if (other.id != wanted || !names.good) continue;
    c.s = other; c.spsBytes = sets[i].n; memcpy(c.sps, p + sets[i].at, sets[i].n); ids = 1u << other.id;
  }
  if (!c.spsBytes) return no(names.good ? "pps-without-sps" : "pps-truncated");
  if (c.hfiLevel() == UINT32_MAX) return no("sps-level");
  for (unsigned i = 0; i < count; ++i) {
    const uint8_t *nal = p + sets[i].at;
    if (c.has(nal, sets[i].n)) continue;
    if (!sps(nal, sets[i].n, other, limits, why)) return false;
    if (ids & (1u << other.id)) return no("sps-id-twice");
    // One session has one picture size, and the firmware's PSC is checked against one profile, level and POC type.
    if (other.codedWidth != c.s.codedWidth || other.codedHeight != c.s.codedHeight || other.left != c.s.left || other.top != c.s.top ||
        other.width != c.s.width || other.height != c.s.height || other.profile != c.s.profile || other.level != c.s.level ||
        other.pocType != c.s.pocType || (other.color & kFullRange) != (c.s.color & kFullRange)) return no("sps-differ");
    if (!c.add(nal, sets[i].n)) return no("sets-size");
    ids |= 1u << other.id;
    if (other.refs > c.s.refs) c.s.refs = other.refs;
    if (other.maxDpb > c.s.maxDpb) c.s.maxDpb = other.maxDpb;
    if (other.maxReorder > c.s.maxReorder) c.s.maxReorder = other.maxReorder;
    c.s.restricted = c.s.restricted && other.restricted;
    c.s.rangeStated = c.s.rangeStated || other.rangeStated;
    if (other.faster(c.s)) { c.s.timeScale = other.timeScale; c.s.fixedTick = other.fixedTick; }   // the load is the highest rate's
  }
  at = ppsAt;
  for (unsigned i = 0; i < ppsCount; ++i) {
    Set set;
    if (!next(set)) return no("record-short");
    const uint8_t *nal = p + set.at;
    if (c.has(nal, set.n)) continue;
    Bits b{nal + 1, set.n - 1};
    b.ue(); const uint32_t spsId = b.ue();
    other = c.s;   // the profile is the same in every SPS
    if (spsId < 32 && (ids & (1u << spsId))) other.id = spsId;
    Pps v;
    if (!pps(nal, set.n, other, v, why)) return false;
    uint32_t size = 0;
    if (!c.ppsBytes) { c.p = v; c.ppsBytes = set.n; memcpy(c.pps, nal, set.n); }
    else if (v.id == c.p.id || c.find(8, v.id, size)) return no("pps-id-twice");
    else if (!c.add(nal, set.n)) return no("sets-size");
  }
  c.pocType = c.s.pocType; c.lengthSize = (p[4] & 3) + 1;
  return true;
}
struct Picture {
  uint32_t firstMb = 0, type = 0, pps = 0, frame = 0, poc = 0, id = 0;
  int32_t deltaPoc = 0, deltaPoc1 = 0;
  bool idr = false, reference = false;
  // The slice type is not part of it: one picture may have I, P and B slices.
  bool same(const Picture &p) const { return pps == p.pps && frame == p.frame && poc == p.poc && id == p.id &&
    deltaPoc == p.deltaPoc && deltaPoc1 == p.deltaPoc1 && idr == p.idr && reference == p.reference; }
};
inline bool slice(const uint8_t *p, uint32_t n, const Config &c, Picture &v, bool allowCabacPadding = false) {
  if (!c.valid() || !ebsp(p, n, allowCabacPadding && c.p.entropy)) return false;
  const unsigned nal = p[0] & 31;
  if (nal != 1 && nal != 5) return false;
  Bits b{p + 1, n - 1}; v = Picture{};
  v.firstMb = b.ue(); const auto kind = b.ue(); v.type = kind % 5; v.pps = b.ue();
  if (v.firstMb >= c.s.macroblocks() || kind > 9 || v.type > 2 || (c.s.profile == 66 && v.type == 1)) return false;
  Sps otherSps; Pps otherPps;
  const Sps *s = &c.s; const Pps *pps = &c.p;
  if (v.pps != c.p.id) {
    if (!c.select(v.pps, otherSps, otherPps)) return false;
    s = &otherSps; pps = &otherPps;
  }
  v.frame = b.read(s->frameBits); v.idr = nal == 5; v.reference = (p[0] & 0x60) != 0;
  if (v.idr) { v.id = b.ue(); if (v.id > 65535 || v.type != 2 || !v.reference) return false; }
  if (!s->pocType) { v.poc = b.read(s->pocBits); if (pps->bottomPoc) v.deltaPoc = b.se(); }
  if (s->pocType == 1 && !s->deltaZero) { v.deltaPoc = b.se(); if (pps->bottomPoc) v.deltaPoc1 = b.se(); }
  return b.good;
}
// The walk over one sample's length-prefixed NAL units: it stops at each one that goes to the decoder (Config::use) and passes the
// others and zero padding. The sample's check, its Annex-B size and the copy use this one walk, so they agree on every byte.
struct Walk {
  const uint8_t *p; uint32_t n; const Config &c;
  uint32_t at = 0, size = 0; const uint8_t *nal = nullptr;
  bool have = false, good = true;   // have: a slice was seen; good: false after a refusal
  bool next() {
    while (n - at >= c.lengthSize) {
      const uint32_t len = Config::length(p + at, c.lengthSize); at += c.lengthSize;
      if (len > n - at) return good = false;
      nal = p + at; at += len;
      if (!len) continue;
      size = unpadded(nal, len);
      const Config::Use use = c.use(nal, size, have);
      if (use == Config::Use::Refuse) return good = false;
      if (use == Config::Use::Forward) { have = have || picture(); return true; }
    }
    while (at < n) if (p[at++]) return good = false;
    return false;
  }
  bool picture() const { return (nal[0] & 31) == 1 || (nal[0] & 31) == 5; }
};
// The slices of one unit: one picture from macroblock 0 on, in macroblock order.
struct Slices {
  Picture first; uint32_t previousMb = 0; bool have = false;
  bool add(const uint8_t *nal, uint32_t n, const Config &c) {
    Picture current;
    if (!slice(nal, n, c, current)) return false;
    if (!have) { if (current.firstMb) return false; first = current; have = true; }
    else if (!first.same(current) || current.firstMb <= previousMb) return false;
    previousMb = current.firstMb;
    return true;
  }
};
inline bool accessUnit(const uint8_t *p, uint32_t n, const Config &c, Picture *picture = nullptr, uint32_t cap = MaxAu) {
  if (!p || !c.valid() || n < 6 || c.parameterBytes() > cap || n > cap - c.parameterBytes()) return false;
  // A shorter length grows to a four-byte start code: the grown unit must fit the same bound.
  uint32_t room = cap - c.parameterBytes();
  Slices slices;
  Walk w{p, n, c};
  while (w.next()) {
    if (room < 4 || w.size > room - 4) return false;
    room -= w.size + 4;
    if (w.picture() && !slices.add(w.nal, w.size, c)) return false;
  }
  if (!w.good || !slices.have) return false;
  if (picture) *picture = slices.first;
  return true;
}
// The Annex-B size of a sample, without the parameter sets: what writeAnnexB writes. 0 when malformed.
inline uint32_t annexBBytes(const uint8_t *p, uint32_t n, const Config &c) {
  uint32_t bytes = 0;
  Walk w{p, n, c};
  while (w.next()) { if (w.size > UINT32_MAX - 4 - bytes) return 0; bytes += w.size + 4; }
  return w.good ? bytes : 0;
}
// For a private AU already checked by accessUnit. Here cap bounds only the
// destination, so subsequent AUs need no spare space for the parameter sets.
inline uint32_t writeAnnexB(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const Config &c, bool prepend) {
  if (!p || !out || !c.valid() || n < 6) return 0;
  if ((prepend && c.parameterBytes() > cap) || (prepend && (c.spsBytes > sizeof c.sps || c.ppsBytes > sizeof c.pps || c.moreBytes > sizeof c.more))) return 0;
  uint32_t at = 0;
  const uint8_t start[4] = {0,0,0,1};
  if (prepend) {
    memcpy(out, start, 4); memcpy(out + 4, c.sps, c.spsBytes);
    at = c.spsBytes + 4; memcpy(out + at, start, 4); memcpy(out + at + 4, c.pps, c.ppsBytes); at += c.ppsBytes + 4;
    for (uint32_t in = 0; in < c.moreBytes;) {
      const uint32_t len = Config::length(c.more + in, 4);
      memcpy(out + at, start, 4); memcpy(out + at + 4, c.more + in + 4, len); in += len + 4; at += len + 4;
    }
  }
  Walk w{p, n, c};
  while (w.next()) {
    if (cap - at < 4 || w.size > cap - at - 4) return 0;
    memcpy(out + at, start, 4); memcpy(out + at + 4, w.nal, w.size); at += w.size + 4;
  }
  return w.good ? at : 0;
}
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const Config &c, bool prepend) {
  if (!out || !accessUnit(p, n, c, nullptr, cap)) return 0;
  return writeAnnexB(p, n, out, cap, c, prepend);
}
inline bool normalized(const uint8_t *p, uint32_t n, const Config &c, Picture *picture = nullptr, uint32_t cap = MaxAu) {
  if (!p || !c.valid() || n < 6 || n > cap) return false;
  uint32_t at = 0;
  Slices slices;
  while (at != n) {
    if (n - at < 6 || p[at] || p[at+1] || p[at+2] || p[at+3] != 1) return false;
    const uint32_t begin = at + 4; uint32_t end = begin;
    while (end + 4 <= n && (p[end] || p[end+1] || p[end+2] || p[end+3] != 1)) ++end;
    if (end + 4 > n) end = n;
    const uint32_t len = end - begin, kind = p[begin] & 31;
    // Only what the walk forwards is in the stream.
    if (!ebsp(p + begin, len) || c.use(p + begin, len, slices.have) != Config::Use::Forward) return false;
    if ((kind == 1 || kind == 5) && !slices.add(p + begin, len, c)) return false;
    at = end;
  }
  if (slices.have && picture) *picture = slices.first;
  return slices.have;
}
} }
