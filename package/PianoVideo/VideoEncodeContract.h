// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Shared copy and AVC framing for the bounded VT encoder. Callers supply stable,
// CPU-readable source mappings and perform authorization and cache handoff.
#pragma once
#include <stddef.h>
#include "VideoEncode.h"
#include "vt/PianoVideoAVC.h"

namespace pianovideo::enc {

struct InputPlane {
  size_t offset, stride;
};

struct InputView {
  const uint8_t *data;
  size_t bytes;
  uint32_t format, width, height;
  const InputPlane *planes;
  size_t planeCount;
};

inline bool overlaps(uintptr_t a, size_t aBytes, uintptr_t b, size_t bBytes)
{
  return a <= b ? b - a < aBytes : a - b < bBytes;
}

inline bool valid420v(const InputView &src)
{
  const unsigned sample = src.format == kX420 ? 2u : 1u;
  if (!src.data || src.bytes > UINTPTR_MAX - uintptr_t(src.data) || (src.format != k420v && src.format != kX420) ||
      !valid420Dimensions(src.width, src.height) || !src.planes || src.planeCount != 2) return false;
  size_t extent[2];
  for (unsigned i = 0; i < 2; ++i) {
    const auto [offset, stride] = src.planes[i];
    const size_t rows = i ? src.height / 2 : src.height;
    if (offset > src.bytes || stride < size_t(src.width) * sample || stride > (src.bytes - offset) / rows) return false;
    extent[i] = stride * rows;
  }
  return !overlaps(src.planes[0].offset, extent[0], src.planes[1].offset, extent[1]);
}

// Validate the complete mapped plane extents before touching RAW, and initialize all Iris padding.
inline bool copy420v(InputView src, uint8_t *raw, size_t rawCapacity, const Geometry &g)
{
  const unsigned sample = src.format == kX420 ? 2u : 1u;
  if (!raw || src.width != g.width || src.height != g.height || bool(sample == 2) != g.tenBit ||
      rawCapacity < g.rawBytes || !valid420v(src) ||
      overlaps(uintptr_t(src.data), src.bytes, uintptr_t(raw), g.rawBytes)) return false;
  // Snapshot the descriptors before writing the destination.
  const InputPlane planes[2] = {src.planes[0], src.planes[1]};
  memset(raw, 0, g.rawBytes);
  for (unsigned i = 0; i < 2; ++i) {
    const auto [offset, stride] = planes[i];
    const size_t rows = i ? g.height / 2 : g.height;
    uint8_t *out = raw + (i ? g.uvOffset : 0);
    for (size_t row = 0; row < rows; ++row)
      memcpy(out + row * g.stride, src.data + offset + row * stride, size_t(g.width) * sample);
  }
  return true;
}

inline bool copy420v(InputView src, uint8_t *raw, size_t rawCapacity)
{
  Geometry g;
  return g.configure(src.width, src.height, CodecEncodeAvc, RcVbrCfr, src.format == kX420) &&
         copy420v(src, raw, rawCapacity, g);
}

inline void scaleFullRange420(const InputView &src, uint8_t *raw, const Geometry &g)
{
  for (unsigned row = 0; row < g.height; ++row) {
    const auto *in = src.data + src.planes[0].offset + row * src.planes[0].stride;
    auto *out = raw + row * g.stride;
    for (unsigned x = 0; x < g.width; ++x)
      out[x] = uint8_t(16 + (in[x] * 219 + 127) / 255);
  }
  for (unsigned row = 0; row < g.height / 2; ++row) {
    const auto *in = src.data + src.planes[1].offset + row * src.planes[1].stride;
    auto *out = raw + g.uvOffset + row * g.stride;
    // CoreVideo's 420f chroma is [1,255], centered on 128. Map 0 to
    // the same lower endpoint as 1 to keep out-of-range input bounded.
    for (unsigned x = 0; x < g.width; ++x)
      out[x] = uint8_t(16 + ((in[x] ? in[x] - 1 : 0) * 224 + 127) / 254);
  }
}

inline uint8_t bt709Luma(const uint8_t *bgra)
{
  // BT.709 R'G'B' weights in Q16, scaled by 219/255 for video range.
  return uint8_t(16 + ((11966 * bgra[2] + 40254 * bgra[1] + 4064 * bgra[0] + 32768) >> 16));
}

inline void convertBgra420(const InputView &src, uint8_t *raw, const Geometry &g)
{
  const auto [offset, stride] = src.planes[0];
  for (unsigned row = 0; row < g.height; row += 2) {
    const auto *top = src.data + offset + row * stride;
    const auto *bottom = top + stride;
    auto *yTop = raw + row * g.stride;
    auto *yBottom = yTop + g.stride;
    auto *uv = raw + g.uvOffset + row / 2 * g.stride;
    for (unsigned x = 0; x < g.width; x += 2) {
      const auto *a = top + size_t(x) * 4;
      const auto *b = bottom + size_t(x) * 4;
      yTop[x] = bt709Luma(a);
      yTop[x + 1] = bt709Luma(a + 4);
      yBottom[x] = bt709Luma(b);
      yBottom[x + 1] = bt709Luma(b + 4);
      const int blue = a[0] + a[4] + b[0] + b[4];
      const int green = a[1] + a[5] + b[1] + b[5];
      const int red = a[2] + a[6] + b[2] + b[6];
      // Average the four unrounded Cb/Cr values. Q16 weights include
      // 224/255, and two extra bits divide the channel sums by four.
      constexpr int midpointAndRounding = (128 << 18) + (1 << 17);
      uv[x] = uint8_t((midpointAndRounding - 6596 * red - 22188 * green + 28784 * blue) >> 18);
      uv[x + 1] = uint8_t((midpointAndRounding + 28784 * red - 26145 * green - 2639 * blue) >> 18);
    }
  }
}

inline bool validEncoderInput(const InputView &src, bool tenBit)
{
  if (tenBit) return src.format == kX420 && valid420v(src);
  if (src.format == k420v) return valid420v(src);
  const bool bgra = src.format == kBgra;
  if ((!bgra && src.format != k420f) || !valid420Dimensions(src.width, src.height) ||
      !src.data || src.bytes > UINTPTR_MAX - uintptr_t(src.data) || !src.planes ||
      src.planeCount != (bgra ? 1u : 2u)) return false;
  const auto [offset, stride] = src.planes[0];
  const uint64_t rowBytes = uint64_t(src.width) * (bgra ? 4 : 1);
  if (!planeFits(offset, stride, src.height, rowBytes, src.bytes)) return false;
  if (bgra) return true;
  const auto [uvOffset, uvStride] = src.planes[1];
  return planeFits(uvOffset, uvStride, src.height / 2, rowBytes, src.bytes) &&
         uvOffset >= offset + uint64_t(src.height - 1) * stride + rowBytes;
}

// Convert directly into Iris RAW. Even active dimensions guarantee whole
// 2x2 chroma samples, including at the right and bottom edges.
inline bool copyEncoderInput(const InputView &src, uint8_t *raw, size_t rawCapacity, const Geometry &g)
{
  if (src.format == k420v || src.format == kX420) return copy420v(src, raw, rawCapacity, g);
  if (src.width != g.width || src.height != g.height || !validEncoderInput(src, g.tenBit) ||
      !raw || rawCapacity < g.rawBytes || g.rawBytes > UINTPTR_MAX - uintptr_t(raw) ||
      overlaps(uintptr_t(src.data), src.bytes, uintptr_t(raw), g.rawBytes) ||
      !planeFits(0, g.stride, g.height, g.width, g.uvOffset) ||
      !planeFits(g.uvOffset, g.stride, g.height / 2, g.width, g.rawBytes)) return false;

  // Snapshot plane metadata before clearing the output. A padded source
  // needs only its active bytes on the final row of each plane.
  const bool bgra = src.format == kBgra;
  const InputPlane planes[] = {src.planes[0], bgra ? InputPlane{} : src.planes[1]};
  InputView input = src;
  input.planes = planes;
  memset(raw, 0, g.rawBytes);
  if (bgra) convertBgra420(input, raw, g);
  else scaleFullRange420(input, raw, g);
  return true;
}

struct FramedSample {
  uint32_t bytes = 0;
  bool sync = false;
};

// One Iris FBD per access unit, with the session's profile/level, its crop and no B slices.
// Validate framing, parameter sets and picture identity. Slice entropy remains opaque.
// The first IDR carries both parameter sets, and subsequent joined headers must match.
// SPS/PPS move into avcC, AUD/filler are omitted and prefix SEI and slices retain their EBSP bytes.
class AvcFraming {
  avc::Config format;
  uint32_t profileIdc = 100, levelIdc = 50, sessionMaxAnnexB = kAvc1080p.bitstreamBytes;
  Geometry expected;

public:
  AvcFraming() { expect(AvcHigh, Level50, kAvc1080p); }
  // The HFI level enum is V4L2's menu order; the SPS carries level_idc (H.264 Table A-1).
  static uint32_t levelIdcFor(uint32_t hfiLevel)
  {
    static constexpr uint32_t kLevels[] = {10, 9, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60};
    return hfiLevel < sizeof kLevels / sizeof *kLevels ? kLevels[hfiLevel] : 0;
  }
  void expect(uint32_t hfiProfile, uint32_t hfiLevel, const Geometry &g)
  {
    profileIdc = hfiProfile == AvcMain ? 77u : hfiProfile == AvcHigh || hfiProfile == AvcConstrainedHigh ? 100u : 66u;
    levelIdc = levelIdcFor(hfiLevel);
    expected = g;
    sessionMaxAnnexB = g.bitstreamBytes ? g.bitstreamBytes : kAvc1080p.bitstreamBytes;
  }
  static constexpr uint32_t MaxAnnexB = kWorst.bitstreamBytes;
  static constexpr uint32_t MaxNals = 64;
  static constexpr uint32_t MaxAvcc = MaxAnnexB + MaxNals;
  static constexpr uint32_t MaxAvcC = 15 + 2 * avc::MaxParameter;

  FramedSample convert(const uint8_t *annexB, size_t bytes, uint8_t *out, size_t capacity)
  {
    if (!annexB || !out || bytes < 5 || bytes > sessionMaxAnnexB) return {};
    uint32_t at = 0;
    while (at < bytes && !annexB[at]) ++at;
    if (at < 2 || at == bytes || annexB[at++] != 1) return {};

    Nal kept[MaxNals];
    unsigned count = 0, keptCount = 0;
    uint32_t total = 0, previousMb = 0;
    bool havePicture = false;
    avc::Picture first;
    avc::Config incoming;

    for (;;) {
      const uint32_t start = at;
      // A run of at least two zeros followed by 1 starts the next NAL. Zeros
      // before that delimiter or at the end of the access unit are Annex-B padding.
      uint32_t end = start;
      for (; at < bytes; ++at) {
        if (!annexB[at]) continue;
        if (annexB[at] == 1 && at - end >= 2) break;
        end = at + 1;
      }
      const uint8_t *p = annexB + start;
      const uint32_t n = end - start;
      if (++count > MaxNals || n < 2 || (p[0] & 0x80)) return {};
      const uint8_t type = p[0] & 31;
      const bool reference = (p[0] & 0x60) != 0;
      if (type == 7) {
        if (havePicture || incoming.spsBytes || !reference || !avc::sps(p, n, incoming.s, avc::kWide, true)) return {};
        const auto &s = incoming.s;
        if (s.profile != profileIdc || s.level != levelIdc || s.codedWidth != expected.codedWidth ||
            s.codedHeight != expected.codedHeight || s.width != expected.width || s.height != expected.height ||
            s.left || s.top || s.right || s.bottom != expected.codedHeight - expected.height)
          return {};
        memcpy(incoming.sps, p, n);
        incoming.spsBytes = n;
      } else if (type == 8) {
        if (havePicture || !incoming.spsBytes || incoming.ppsBytes || !reference ||
            !avc::pps(p, n, incoming.s, incoming.p)) return {};
        memcpy(incoming.pps, p, n);
        incoming.ppsBytes = n;
      } else if (type == 9) {
        if (count != 1 || reference || n != 2 || (p[1] & 31) != 16) return {};
      } else if (type == 12) {
        if (reference || p[n - 1] != 0x80) return {};
        for (uint32_t i = 1; i < n - 1; ++i)
          if (p[i] != 0xff) return {};
      } else {
        if (type == 1 || type == 5) {
          const bool joined = incoming.spsBytes != 0;
          if (joined && (!incoming.valid() || type != 5 || (format.valid() && !format.same(incoming)))) return {};
          avc::Picture current;
          if (!avc::slice(p, n, joined ? incoming : format, current, true) || current.type == 1) return {};
          if (havePicture) {
            if (!first.same(current) || current.firstMb <= previousMb) return {};
          } else {
            if (current.firstMb || (!format.valid() && !current.idr)) return {};
            first = current;
            havePicture = true;
          }
          previousMb = current.firstMb;
        } else if (type != 6 || reference || havePicture || !avc::ebsp(p, n) || !validSei(p, n)) {
          return {};
        }
        kept[keptCount++] = {start, n, type};
        total += 4 + n;
      }
      if (at == bytes) break;
      ++at;
    }
    if (!havePicture || total > capacity || overlaps(uintptr_t(annexB), bytes, uintptr_t(out), total)) return {};
    for (unsigned i = 0; i < keptCount; ++i) {
      const auto &nal = kept[i];
      out[0] = uint8_t(nal.size >> 24);
      out[1] = uint8_t(nal.size >> 16);
      out[2] = uint8_t(nal.size >> 8);
      out[3] = uint8_t(nal.size);
      memcpy(out + 4, annexB + nal.offset, nal.size);
      out += 4 + nal.size;
    }
    if (incoming.valid()) format = incoming;
    return {total, first.idr};
  }

  // AVCDecoderConfigurationRecord for avc1 with 4-byte NAL lengths and one SPS/PPS pair.
  uint32_t writeAvcC(uint8_t *out, size_t capacity) const
  {
    if (!format.valid() || !out || capacity < 15 + format.spsBytes + format.ppsBytes) return 0;
    const uint8_t header[] = {1, format.sps[1], format.sps[2], format.sps[3], 0xff, 0xe1,
                              uint8_t(format.spsBytes >> 8), uint8_t(format.spsBytes)};
    memcpy(out, header, sizeof header);
    auto *pps = out + sizeof header + format.spsBytes;
    memcpy(out + sizeof header, format.sps, format.spsBytes);
    pps[0] = 1;
    pps[1] = uint8_t(format.ppsBytes >> 8);
    pps[2] = uint8_t(format.ppsBytes);
    memcpy(pps + 3, format.pps, format.ppsBytes);
    const uint8_t high[] = {0xfd, 0xf8, 0xf8, 0}; // 4:2:0, 8-bit luma/chroma, zero SPS extensions
    memcpy(pps + 3 + format.ppsBytes, high, sizeof high);
    return 15 + format.spsBytes + format.ppsBytes;
  }

private:
  static bool validSei(const uint8_t *p, uint32_t n)
  {
    avc::Bits bits{p + 1, n - 1};
    bool haveMessage = false;
    while (bits.good) {
      avc::Bits tail = bits;
      if (tail.end()) return haveMessage;
      while (bits.read(8) == 255 && bits.good) {}   // payload type
      uint32_t bytes = 0, octet;
      do {
        octet = bits.read(8);
        bytes += octet;
        if (bytes > n) return false;
      } while (octet == 255 && bits.good);
      for (uint32_t i = 0; i < bytes && bits.good; ++i) bits.read(8);
      haveMessage = true;
    }
    return false;
  }
};
} // namespace pianovideo::enc
