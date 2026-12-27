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
constexpr uint32_t MaxAu = kAuNarrow;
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
  // Defined VP9 levels pass through; admission classifies an over-budget
  // level as a hardware decline so VT can select another decoder. Any other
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
// The one bounded header-prefix read of byte 0, in the uncompressed_header's bit
// order: frame_marker(2) profile_low(1) profile_high(1) [reserved, profiles > 2
// only] show_existing_frame(1) frame_type(1). The first sample must start a key
// frame; every later sample (each VT sample one frame or one whole superframe,
// never split) is checked for the marker and the profile only.
inline bool framePrefix(const uint8_t *p, uint32_t n, const Config &c, Picture &out) {
  if (!n || (p[0] >> 6) != 2) return false;
  const uint32_t profile = ((p[0] >> 4) & 1) * 2 + ((p[0] >> 5) & 1);
  if (profile != c.profile) return false;
  out.showExisting = (p[0] & 0x08) != 0; // no reserved bit in profiles 0 and 2
  if (!out.showExisting && n < ((p[0] & 4) ? 2u : 4u)) return false;
  out.idr = !out.showExisting && !(p[0] & 0x04);
  out.reference = !out.showExisting;
  out.hiddenOnly = out.hasHidden = !out.showExisting && !(p[0] & 0x02);
  out.decodeFrames = out.showExisting ? 0 : 1;
  return true;
}
inline bool accessUnit(const uint8_t *p, uint32_t n, const Config &c, Picture *v = nullptr, uint32_t cap = MaxAu) {
  Picture first;
  if (!p || !c.valid() || !n || n > cap) return false;
  const unsigned marker = p[n-1];
  if ((marker & 0xe0) == 0xc0) {
    // A superframe is one HFI input. Read its bounded index to charge hidden
    // decodes to the luma budget; the firmware retains the original bytes.
    const unsigned frames = (marker & 7) + 1, mag = ((marker >> 3) & 3) + 1;
    const unsigned indexBytes = 2 + frames*mag;
    // A marker-like payload byte without a matching index is a single frame.
    if (n <= indexBytes || p[n-indexBytes] != marker) return framePrefix(p,n,c,v ? *v : first);
    const uint8_t *index = p+n-indexBytes+1;
    uint32_t used = 0;
    for (unsigned i = 0; i < frames; ++i) {
      uint32_t bytes = 0;
      for (unsigned j = 0; j < mag; ++j) bytes |= uint32_t(*index++) << (8*j);
      Picture picture;
      if (bytes > n-indexBytes-used || !framePrefix(p+used,bytes,c,picture)) return false;
      if (i == 0) first = picture;
      else {
        first.decodeFrames += picture.decodeFrames;
        first.idr |= picture.idr;
        first.showExisting |= picture.showExisting;
        first.hiddenOnly &= picture.hiddenOnly;
        first.hasHidden |= picture.hasHidden;
      }
      used += bytes;
    }
    if (used != n-indexBytes) return false;
  } else if (!framePrefix(p,n,c,first)) return false;
  if (v) *v = first;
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
