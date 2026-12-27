// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Bounded VP9 profile 0/2 vpcC admission.
// VP9 has no parameter sets: the configuration and active dimensions come from
// the vpcC/ImageDescription at dsta, and the firmware's PSC re-checks them.
// A sample is one complete VP9 frame or superframe; the host reads the bounded superframe index and each
// uncompressed header's first byte (frame marker, profile, show-existing and
// frame type) and never parses coding syntax — the firmware validates that.
#pragma once
#include <stdint.h>
#include "PianoVideoRange.h"
#include <string.h>
namespace pianovideo { namespace vp9 {
constexpr uint32_t kAuNarrow = 1u << 20, kAuWide = 8u << 20;   // the AU caps in force, like AVC/HEVC
constexpr uint32_t MaxAu = kAuWide;
// SM8750 uses the SM8550 HFI decoder menu, which ends at 6.0.
constexpr uint32_t kMaxLevelByte = 60;
struct Config {
  uint32_t profile = 0, levelByte = 0, bitDepth = 8, chromaSubsampling = 0;
  uint32_t primaries = 0, transfer = 0, matrix = 0;   // carried, never gating
  uint32_t width = 0, height = 0;                     // the active dimensions from the ImageDescription
  bool fullRange = false, rangeStated = false;
  bool valid() const { return width && height && (profile == 0 ? bitDepth == 8 : profile == 2 && bitDepth == 10); }
  bool same(const Config &c) const { return profile == c.profile && levelByte == c.levelByte &&
    bitDepth == c.bitDepth && chromaSubsampling == c.chromaSubsampling && width == c.width && height == c.height; }
  uint32_t parameterBytes() const { return 0; }   // a VP9 sample is a complete frame: nothing is prepended
  uint32_t format() const { return 0x76703039u; } // vp09
  uint32_t pixelFormat() const { return decodePixelFormat(bitDepth, fullRange); }
  uint32_t hfiProfile() const { return profile; }
  uint32_t hfiLevel() const {
    // WebKit's WebM parser supplies L1.0 even for UHD. For this wide
    // placeholder or unspecified level, configure the tested L5.1 envelope;
    // above 4096 wide, level 6.0 - the firmware's top VP9 level and the
    // first row that holds an 8K picture.
    if ((width > 1920 || height > 1080) && (levelByte == 0 || levelByte == 10))
      return uint64_t(width) * height > 8912896 ? 11 : 9;
    if (!levelByte) return 0;
    const uint32_t level = levelByte > kMaxLevelByte ? kMaxLevelByte : levelByte;
    return (level / 10 - 1) * 2 + level % 10 + (level >= 60);
  }
};
// The MP4 FullBox body or one of the older unpacked VT transport records.
inline bool parseVpcC(const uint8_t *p, uint32_t n, Config &c) {
  c = Config{};
  if (!p || (n != 20 && n != 12)) return false;
  if (n == 12 && p[0] == 1) {
    // VP Codec ISO Media File Format Binding: FullBox v1/flags 0, followed
    // by the packed 8-byte VPCodecConfigurationRecord. Both 420 sitings work.
    if (p[10] || p[11] ||
        ((p[6] >> 1) & 7) > 1) return false;
    c.rangeStated = true; c.fullRange = p[6] & 1;
    c.profile = p[4]; c.levelByte = p[5]; c.bitDepth = p[6] >> 4;
    c.chromaSubsampling = p[6] & 0x0e;
    c.primaries = p[7]; c.transfer = p[8]; c.matrix = p[9];
  } else {
    // Also accept the existing unpacked transport records.
    if (p[0] != (n == 20 ? 1 : 0) || (n == 20 && (p[8] || p[9])) || p[4]) return false;
    c.profile = p[1]; c.levelByte = p[2]; c.bitDepth = p[3];
    c.primaries = p[5]; c.transfer = p[6]; c.matrix = p[7];
  }
  if (c.profile != 0 && c.profile != 2) return false;
  // Defined VP9 levels pass through to the HFI menu. Any other
  // byte means "unspecified" (0): FFmpeg's videotoolbox path (IINA) writes
  // AV_LEVEL_UNKNOWN (-99 = 157) there and some writers use 0xFF, and the
  // level is advisory, so rejecting would only force software decode.
  if (c.levelByte && (c.levelByte < 10 || c.levelByte > 62 ||
      c.levelByte % 10 > (c.levelByte >= 50 ? 2u : 1u))) c.levelByte = 0;
  if (c.profile == 0 ? c.bitDepth != 8 : c.bitDepth != 10) return false;
  return true;
}
struct Picture {
  bool idr = false, reference = false;   // key frame / references an earlier picture
  bool showExisting = false;             // re-shows an existing DPB picture (no new decode)
  bool hiddenOnly = false, hasHidden = false;
  unsigned decodeFrames = 0;
};
// Parse the minimal VP9 uncompressed header bits needed to identify keyframe and show_frame.
inline bool framePrefix(const uint8_t *p, uint32_t n, Picture &out) {
  out = Picture{};
  if (!p || !n) return false;
  uint32_t bitPos = 0;
  auto bit = [&]() -> int {
    const uint32_t byteIdx = bitPos >> 3;
    if (byteIdx >= n) return -1;
    const int v = (p[byteIdx] >> (7u - (bitPos & 7u))) & 1u;
    ++bitPos;
    return v;
  };
  auto bits = [&](unsigned k) -> int32_t {
    uint32_t v = 0;
    for (unsigned i = 0; i < k; ++i) {
      const int b = bit();
      if (b < 0) return -1;
      v = (v << 1) | uint32_t(b);
    }
    return int32_t(v);
  };
  if (bits(2) != 2) return false; // frame_marker == 2
  const int pLow = bit(), pHigh = bit();
  if (pLow < 0 || pHigh < 0) return false;
  const uint32_t profile = uint32_t(pLow | (pHigh << 1));
  if (profile == 3 && bit() < 0) return false;
  const int showExisting = bit();
  if (showExisting < 0) return false;
  if (showExisting) {
    out.showExisting = true;
    out.decodeFrames = 0;
    return bits(3) >= 0; // frame_to_show_map_idx (1 byte total for Profile 0/2 per VP9 §6.2)
  }
  if (n < 2) return false;
  const int frameType = bit(), showFrame = bit(), errResilient = bit();
  if (frameType < 0 || showFrame < 0 || errResilient < 0) return false;
  out.idr = (frameType == 0);
  out.decodeFrames = 1;
  out.reference = true;
  out.hasHidden = out.hiddenOnly = !showFrame;
  if (out.idr) {
    if (bits(24) != 0x498342) return false; // VP9 keyframe sync code
  }
  (void)profile;
  return true;
}

inline bool accessUnit(const uint8_t *p, uint32_t n, const Config &c, Picture *v = nullptr, uint32_t cap = MaxAu) {
  if (!p || !n || n > cap || !c.valid()) return false;
  Picture pic;
  const uint8_t marker = p[n - 1];
  if ((marker & 0xe0u) == 0xc0u) {
    const uint32_t bytesPerSize = ((marker >> 3) & 3u) + 1u;
    const uint32_t count = (marker & 7u) + 1u;
    const uint32_t indexSize = 2u + count * bytesPerSize;
    if (n > indexSize && p[n - indexSize] == marker) {
      const uint8_t *idx = p + (n - indexSize + 1u);
      uint32_t sizes[8] = {};
      uint64_t sum = 0;
      for (uint32_t i = 0; i < count; ++i) {
        uint32_t sz = 0;
        for (uint32_t b = 0; b < bytesPerSize; ++b) sz |= uint32_t(idx[i * bytesPerSize + b]) << (8u * b);
        sizes[i] = sz;
        sum += sz;
      }
      if (sum == uint64_t(n - indexSize)) {
        uint32_t off = 0;
        for (uint32_t i = 0; i < count; ++i) {
          Picture sub;
          if (!sizes[i] || !framePrefix(p + off, sizes[i], sub)) return false;
          pic.idr |= sub.idr;
          pic.reference |= sub.reference;
          pic.decodeFrames += sub.decodeFrames;
          pic.hiddenOnly = i ? pic.hiddenOnly && sub.hiddenOnly : sub.hiddenOnly;
          pic.hasHidden |= sub.hasHidden;
          pic.showExisting = pic.showExisting || sub.showExisting;
          off += sizes[i];
        }
        if (v) *v = pic;
        return true;
      }
    }
  }
  if (!framePrefix(p,n,pic)) return false;
  if (v) *v = pic;
  return true;
}
inline bool normalized(const uint8_t *p, uint32_t n, const Config &c, Picture *v = nullptr, uint32_t cap = MaxAu) {
  return accessUnit(p, n, c, v, cap);
}
// No parameter prefix exists: the validated sample goes to the bitstream slot unchanged.
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const Config &c, bool) {
  if (!out || !accessUnit(p, n, c, nullptr, cap) || n > cap) return 0;
  memcpy(out, p, n);
  return n;
}
} }
