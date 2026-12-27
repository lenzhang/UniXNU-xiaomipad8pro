// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// AV1 Main. Preserve configOBUs and classify the entire temporal unit.
#pragma once
#include <stdint.h>
#include "PianoVideoRange.h"
#include <string.h>
namespace pianovideo { namespace av1 {
constexpr uint32_t kAuNarrow = 1u << 20, kAuWide = 8u << 20;   // the AU caps in force, like AVC/HEVC/VP9
constexpr uint32_t MaxAu = kAuWide;
// The firmware's LEVEL_AV1 menu is the V4L2 av1_level enum, whose index equals the
// sequence header's seq_level_idx for the defined range: 2.0 is 0, 6.1 is 17.
constexpr uint32_t kMaxLevel = 17, kMaximumParameters = 31;
constexpr uint32_t kMaxConfigObus = 4096;
struct Config {
  uint8_t configObus[kMaxConfigObus] = {};
  uint32_t configObusBytes = 0, color = 0x14000003u;
  uint32_t profile = 0, level = 0, bitDepth = 8, tier = 0, chromaSamplePosition = 0;
  uint32_t width = 0, height = 0;   // the active dimensions from the ImageDescription
  bool reducedHeader = false;       // reduced_still_picture_header implies show_frame
  bool fullRange = false, rangeStated = false;
  bool valid() const { return width && height && profile == 0 && (bitDepth == 8 || bitDepth == 10); }
  bool same(const Config &c) const { return profile == c.profile && level == c.level && bitDepth == c.bitDepth &&
    tier == c.tier && chromaSamplePosition == c.chromaSamplePosition && width == c.width && height == c.height &&
    configObusBytes == c.configObusBytes && !memcmp(configObus, c.configObus, configObusBytes); }
  uint32_t parameterBytes() const { return configObusBytes; }
  uint32_t format() const { return 0x61763031u; } // av01
  uint32_t pixelFormat() const { return decodePixelFormat(bitDepth, fullRange); }
  uint32_t hfiProfile() const { return profile; }      // V4L2 av1_profile MAIN = 0
  // Keep the signalled index for operating point 0 and format identity.
  // Maximum parameters has no menu entry. Request the top HFI level.
  uint32_t hfiLevel() const { return level == kMaximumParameters ? kMaxLevel : level; }
  uint32_t hfiTier() const { return tier; }
};
struct ObuHead { uint32_t type = 0, header = 0; uint64_t size = 0; };
// One OBU header (AV1 5.3.2, 6.2.2-6.2.3): forbidden bit 7 refused; the reserved bit 0 and the extension
// byte's reserved bits ignored ("The value is ignored by a decoder"). The type is SEQ(1) TD(2) FRAME_HEADER(3)
// TILE_GROUP(4) METADATA(5) FRAME(6) REDUNDANT_FRAME_HEADER(7) TILE_LIST(8) PADDING(15), or a reserved type
// (0, 9..14) when it carries its size field - one without it is the trailing 0x00 garbage byte and stays
// refused. obu_size is a bounded leb128 and never past the unit; an OBU without a size field is the last one.
// A size-less, extension-less OBU may be one byte (a trailing padding OBU). reason, when given, names the
// branch that refused.
inline bool obuHeader(const uint8_t *p, uint32_t n, uint32_t at, ObuHead &h, const char **reason = nullptr) {
  const auto refuse = [&](const char *why) { if (reason) *reason = why; return false; };
  if (!p || at >= n) return refuse("obu-bounds");
  const uint32_t b0 = p[at];
  if (b0 & 0x80) return refuse("obu-forbidden");
  h.type = (b0 >> 3) & 15;
  const bool sized = (b0 & 0x02) != 0;
  if (!sized && (!h.type || (h.type > 8 && h.type != 15))) return refuse("obu-type");   // reserved, unsized
  h.header = 1;
  if (b0 & 0x04) {                // extension_flag: temporal_id, spatial_id, reserved (ignored)
    if (at + 1 >= n) return refuse("obu-bounds");
    h.header = 2;
  }
  h.size = 0;
  if (sized) {                    // has_size_field: leb128 obu_size, bounded by the sample
    uint32_t bytes = 0;
    for (;;) {
      if (bytes == 8) return refuse("obu-size-leb128");
      if (at + h.header + bytes >= n) return refuse("obu-bounds");
      const uint32_t b = p[at + h.header + bytes];
      h.size |= uint64_t(b & 0x7f) << (7 * bytes);
      ++bytes;
      if (!(b & 0x80)) break;
    }
    if (h.size > n - at - h.header - bytes) return refuse("obu-size");
    h.header += bytes;
  } else h.size = n - at - h.header;     // an open OBU must end the unit
  return true;
}
// Best-effort AV1 Sequence Header OBU color_config() parser (AV1 Spec §5.5.1 / §5.5.2)
// to pack HFI_PROP_SIGNAL_COLOR_INFO (including bit 25 fullRange). Leaves colorOut
// unchanged on truncated/synthetic sequence headers.
inline void parseSeqHdrColor(const uint8_t *p, uint32_t n, uint32_t &colorOut) {
  if (!p || n < 4) return;
  uint32_t bitPos = 0;
  bool ok = true;
  auto readBits = [&](unsigned k) -> uint32_t {
    if (!ok) return 0;
    uint32_t v = 0;
    for (unsigned i = 0; i < k; ++i) {
      const uint32_t bi = bitPos >> 3;
      if (bi >= n) { ok = false; return 0; }
      v = (v << 1) | ((p[bi] >> (7u - (bitPos & 7u))) & 1u);
      ++bitPos;
    }
    return v;
  };
  auto skipUvlc = [&]() {
    unsigned zeros = 0;
    while (ok && !readBits(1)) {
      if (++zeros >= 32) { ok = false; return; }
    }
    if (ok && zeros > 0) readBits(zeros);
  };
  const uint32_t seqProfile = readBits(3);
  (void)readBits(1); // still_picture
  const bool reducedStill = readBits(1) != 0;
  if (reducedStill) {
    (void)readBits(5); // seq_level_idx[0]
  } else {
    const bool timingPresent = readBits(1) != 0;
    bool decModelPresent = false;
    uint32_t bdl = 0;
    if (timingPresent) {
      (void)readBits(32); (void)readBits(32);
      if (readBits(1)) skipUvlc();
      decModelPresent = readBits(1) != 0;
      if (decModelPresent) {
        bdl = readBits(5) + 1u;
        (void)readBits(32); (void)readBits(5); (void)readBits(5);
      }
    }
    const bool initDelayPresent = readBits(1) != 0;
    const uint32_t opCnt = readBits(5);
    for (uint32_t i = 0; i <= opCnt && ok; ++i) {
      (void)readBits(12);
      const uint32_t lvl = readBits(5);
      if (lvl > 7) (void)readBits(1);
      if (decModelPresent && readBits(1)) {
        (void)readBits(bdl); (void)readBits(bdl); (void)readBits(1);
      }
      if (initDelayPresent && readBits(1)) (void)readBits(4);
    }
  }
  const uint32_t wBits = readBits(4) + 1u;
  const uint32_t hBits = readBits(4) + 1u;
  (void)readBits(wBits);
  (void)readBits(hBits);
  if (!reducedStill && readBits(1)) {
    (void)readBits(4); (void)readBits(3);
  }
  (void)readBits(3); // sb128, filter_intra, intra_edge_filter
  if (!reducedStill) {
    (void)readBits(4); // interintra, masked, warped, dual_filter
    const bool orderHint = readBits(1) != 0;
    if (orderHint) (void)readBits(2);
    uint32_t forceScreen = 2;
    if (!readBits(1)) forceScreen = readBits(1);
    if (forceScreen > 0 && !readBits(1)) (void)readBits(1);
    if (orderHint) (void)readBits(3);
  }
  (void)readBits(3); // superres, cdef, restoration
  // color_config()
  const bool highBitDepth = readBits(1) != 0;
  if (seqProfile == 2 && highBitDepth) (void)readBits(1);
  const bool monoChrome = (seqProfile != 1) ? (readBits(1) != 0) : false;
  const bool colorDesc = readBits(1) != 0;
  uint32_t primaries = 2, transfer = 2, matrix = 2;
  if (colorDesc) {
    primaries = readBits(8);
    transfer = readBits(8);
    matrix = readBits(8);
  }
  // av1C already enforced 4:2:0 non-monochrome; ignore contradictory monochrome
  // or sRGB identity (1/13/0, which mandates 4:4:4 per AV1 Spec §5.5.2).
  if (!ok || monoChrome || (primaries == 1 && transfer == 13 && matrix == 0)) return;
  const bool fullRange = readBits(1) != 0;
  if (!ok) return;
  colorOut = (matrix & 0xffu) | ((transfer & 0xffu) << 8) | ((primaries & 0xffu) << 16) |
             (uint32_t(colorDesc) << 24) | (fullRange ? (1u << 25) : 0u) | (5u << 26) | (1u << 29);
}

struct ObuWalk {
  bool hasSeqHdr = false;
  bool hasFrame = false, hasHidden = false, showExisting = false;
  uint32_t decodeFrames = 0, lastType = 0;
  bool hasKeyframe = false;
  bool showFrame = false;
  bool reducedStill = false;
  const uint8_t *seqHdr = nullptr;
  uint32_t seqHdrBytes = 0;
};

inline bool walkObus(const uint8_t *p, uint32_t n, ObuWalk *out = nullptr, bool initReducedStill = false, const char **reason = nullptr) {
  if (!p || !n || n > MaxAu) return false;
  ObuWalk w;
  w.reducedStill = initReducedStill;
  uint32_t at = 0;
  while (at < n) {
    ObuHead h;
    if (!obuHeader(p, n, at, h, reason)) return false;
    at += h.header;
    const uint32_t type = h.type, obuSize = uint32_t(h.size);
    w.lastType = type;
    if (type == 1u) {
      w.hasSeqHdr = true;
      w.seqHdr = p + at;
      w.seqHdrBytes = uint32_t(obuSize);
      if (obuSize > 0) w.reducedStill = (p[at] & 0x08u) != 0;
    } else if (type == 3u || type == 6u) {
      w.hasFrame = true;
      if (w.reducedStill) {
        ++w.decodeFrames; w.hasKeyframe = true;
        w.showFrame = true;
      } else if (obuSize > 0) {
        const uint8_t b0 = p[at];
        if (b0 & 0x80u) {
          w.showExisting = true; w.showFrame = true; // show_existing_frame == 1
        } else {
          ++w.decodeFrames;
          if (!(b0 & 0x60u)) w.hasKeyframe = true; // frame_type == KEY_FRAME (0)
          if (b0 & 0x10u) w.showFrame = true;
          else w.hasHidden = true;
        }
      }
    }
    at += uint32_t(obuSize);
  }
  if (out) *out = w;
  return at == n;
}

// AV1CodecConfigurationRecord v1: the four header bytes, then configOBUs when the record
// is longer (every real MP4 carries its sequence header there; the tail is walked by
// configObus). byte 0: marker(1)=1, version(7)=1. byte 1: seq_profile(3), seq_level_idx_0(5).
// byte 2: seq_tier_0(1), high_bitdepth(1), twelve_bit(1), monochrome(1), chroma_subsampling_x(1),
// chroma_subsampling_y(1), chroma_sample_position(2). byte 3: reserved(3) - "SHALL be ignored by
// readers" -, initial_presentation_delay_present(1), initial_presentation_delay_minus_one(4); neither
// is read, and chroma_sample_position is never sent to the firmware, so a reserved value (3) is admitted.
inline bool parseAv1C(const uint8_t *p, uint32_t n, Config &c, const char **reason = nullptr) {
  const auto refuse = [&](const char *why) { if (reason) *reason = why; return false; };
  memset(&c, 0, sizeof(c)); c.color = 0x14000003u;
  if (!p || n < 4 || n > 4 + kMaxConfigObus) return refuse("bounds");
  if (p[0] != 0x81) return refuse("marker-version");   // marker 1, version 1
  c.profile = p[1] >> 5; c.level = p[1] & 31;
  c.tier = (p[2] >> 7) & 1;
  const uint32_t high = (p[2] >> 6) & 1, twelve = (p[2] >> 5) & 1, mono = (p[2] >> 4) & 1;
  const uint32_t subsX = (p[2] >> 3) & 1, subsY = (p[2] >> 2) & 1;
  c.chromaSamplePosition = p[2] & 3;
  if (c.profile != 0) return refuse("profile");       // the hardware lane is Main
  if (c.hfiLevel() > kMaxLevel) return refuse("level");
  if (twelve || mono || !subsX || !subsY) return refuse("bitdepth-or-chroma");   // 8/10-bit 4:2:0 only
  c.bitDepth = high ? 10u : 8u;
  ObuWalk w;
  if (n > 4 && !walkObus(p + 4, n - 4, &w, false, reason)) return false;
  c.configObusBytes = n - 4;
  memcpy(c.configObus, p + 4, c.configObusBytes);
  c.reducedHeader = w.reducedStill;
  if (w.seqHdr) parseSeqHdrColor(w.seqHdr, w.seqHdrBytes, c.color);
  c.fullRange = c.color & (1u << 25);
  c.rangeStated = c.color & (1u << 29);
  return true;
}
struct Picture {
  bool idr = false, reference = false;   // key frame / feeds the DPB
  bool showExisting = false;             // re-shows an existing DPB picture (no new decode)
  bool hiddenOnly = false;
  bool hasHidden = false, hasSeqHdr = false;
  uint32_t obuType = 0, decodeFrames = 0;
};
inline bool accessUnit(const uint8_t *p, uint32_t n, const Config &c, Picture *v = nullptr, uint32_t cap = MaxAu) {
  ObuWalk w;
  if (!c.valid() || n > cap || !walkObus(p, n, &w, c.reducedHeader) || (!w.hasFrame && !w.hasSeqHdr)) return false;
  if (v) {
    v->idr = w.hasKeyframe; v->reference = w.decodeFrames != 0; v->showExisting = w.showExisting;
    v->hasSeqHdr = w.hasSeqHdr;
    v->hasHidden = w.hasHidden; v->hiddenOnly = w.hasFrame && !w.showFrame;
    v->obuType = w.lastType; v->decodeFrames = w.decodeFrames;
  }
  return true;
}
inline bool normalized(const uint8_t *p, uint32_t n, const Config &c, Picture *v = nullptr, uint32_t cap = MaxAu) {
  return accessUnit(p, n, c, v, cap);
}
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const Config &c, bool prepend) {
  ObuWalk w;
  if (!out || !c.valid() || !walkObus(p, n, &w, c.reducedHeader) || (!w.hasFrame && !w.hasSeqHdr)) return 0;
  const uint32_t prefix = (prepend && !w.hasSeqHdr) ? c.configObusBytes : 0;
  if (n > cap || prefix > cap - n || prefix + n > MaxAu) return 0;
  if (prefix) memcpy(out, c.configObus, prefix);
  memcpy(out + prefix, p, n);
  return prefix + n;
}

} }
