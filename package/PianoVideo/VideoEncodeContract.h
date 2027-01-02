// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
// Active depth conversion adapted from Sm8750VideoVTEncoder.h (UPSTREAM-full-session-1227).
// Shared copy and AVC framing for the bounded VT encoder. Callers supply stable,
// CPU-readable source mappings and perform authorization and cache handoff.
#pragma once
#include <stddef.h>
#include "VideoEncode.h"
#include "vt/PianoVideoAVC.h"

namespace pianovideo::enc {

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

// The source segment can end between the bytes of a P010 sample.
inline void copyRawSpan(uint8_t *dst, const uint8_t *src, size_t pos, size_t bytes, bool src10, bool dst10)
{
  if (src10 == dst10) memcpy(dst + pos, src, bytes);
  else if (src10) {
    for (size_t k = !(pos & 1); k < bytes; k += 2) dst[(pos+k)/2] = src[k];
  } else {
    for (size_t k = 0; k < bytes; ++k) {
      dst[2*(pos+k)] = 0;
      dst[2*(pos+k)+1] = src[k];
    }
  }
}

inline void copyBiPlanarInput(const InputView &src, uint8_t *raw, const Geometry &g)
{
  const bool src10 = isP010(src.format);
  for (unsigned i = 0; i < 2; ++i) {
    const auto [offset, stride] = src.planes[i];
    const size_t rows = i ? chromaSamples(g.height) : g.height;
    const size_t rowBytes = (i ? size_t(chromaSamples(g.width)) * 2 : g.width) * (src10 ? 2 : 1);
    uint8_t *out = raw + (i ? g.uvOffset : 0);
    const uint8_t *in = src.data + offset;
    if (src10 == g.tenBit && stride == rowBytes && g.stride == rowBytes) memcpy(out, in, rows * rowBytes);
    else for (size_t row = 0; row < rows; ++row)
      copyRawSpan(out + row*g.stride, in + row*stride, 0, rowBytes, src10, g.tenBit);
  }
}

inline void copyPlanarInput(const InputView &src, uint8_t *raw, const Geometry &g)
{
  const auto [yOffset, yStride] = src.planes[0];
  const auto [cbOffset, cbStride] = src.planes[1];
  const auto [crOffset, crStride] = src.planes[2];
  for (unsigned row = 0; row < g.height; ++row)
    memcpy(raw + row * g.stride, src.data + yOffset + row * yStride, g.width);
  for (unsigned row = 0; row < g.height / 2; ++row) {
    const auto *cb = src.data + cbOffset + row * cbStride;
    const auto *cr = src.data + crOffset + row * crStride;
    auto *out = raw + g.uvOffset + row * g.stride;
    for (unsigned x = 0; x < g.width / 2; ++x) {
      out[2 * x] = cb[x];
      out[2 * x + 1] = cr[x];
    }
  }
}

// P010 stores the sample in the high ten bits of each little-endian word.
// Chroma uses neutral 512. Work bytewise since the staging pointer need not be aligned.
inline void scaleP010Range(uint8_t *raw, const Geometry &g, bool toFull)
{
  for (unsigned plane = 0; plane < 2; ++plane) {
    const unsigned rows = plane ? g.height / 2 : g.height;
    const int low = plane ? 1 : 0, span = 1023 - low;
    const int limitedSpan = plane ? 896 : 876;
    for (unsigned row = 0; row < rows; ++row) {
      auto *out = raw + (plane ? g.uvOffset : 0) + row * g.stride;
      for (unsigned x = 0; x < g.width; ++x, out += 2) {
        const int sample = (int(out[1]) << 2) | (out[0] >> 6);
        const int clipped = sample < 64 ? 0 : sample > 64 + limitedSpan ? limitedSpan : sample - 64;
        const int value = toFull ? low + (clipped * span + limitedSpan / 2) / limitedSpan
                                 : 64 + ((sample > low ? sample - low : 0) * limitedSpan + span / 2) / span;
        out[0] = uint8_t(value << 6);
        out[1] = uint8_t(value >> 2);
      }
    }
  }
}

inline void scale420Range(uint8_t *raw, const Geometry &g, bool toFull)
{
  for (unsigned row = 0; row < g.height; ++row) {
    auto *out = raw + row * g.stride;
    for (unsigned x = 0; x < g.width; ++x) {
      const int sample = out[x];
      const int limited = sample < 16 ? 16 : sample > 235 ? 235 : sample;
      out[x] = toFull ? uint8_t(((limited - 16) * 255 + 109) / 219) : uint8_t(16 + (sample * 219 + 127) / 255);
    }
  }
  const unsigned uvBytes = chromaSamples(g.width) * 2;
  for (unsigned row = 0; row < chromaSamples(g.height); ++row) {
    auto *out = raw + g.uvOffset + row * g.stride;
    // CoreVideo full-range chroma spans [1,255], with neutral at 128.
    for (unsigned x = 0; x < uvBytes; ++x) {
      const int sample = out[x];
      const int limited = sample < 16 ? 16 : sample > 240 ? 240 : sample;
      out[x] = toFull ? uint8_t(1 + ((limited - 16) * 254 + 112) / 224)
                      : uint8_t(16 + ((sample ? sample - 1 : 0) * 224 + 127) / 254);
    }
  }
}

// Two little-endian BGRA pixels in independent 32-bit lanes. Each Q16
// dot product including the video-range bias fits in 24 bits. Use integer
// registers only (kernel builds), with memcpy for unaligned source rows.
inline uint64_t bgraPair(const uint8_t *src, uint8_t *y, bool pair)
{
  uint64_t pixels;
  if (pair) memcpy(&pixels, src, sizeof pixels);
  else {
    uint32_t last;
    memcpy(&last, src, sizeof last);
    pixels = last | (uint64_t(last) << 32);
  }
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  pixels = __builtin_bswap64(pixels);
#endif
  constexpr uint64_t ones = 0x100000001ull, mask = ones * 255;
  const uint64_t luma = (pixels & mask) * 4064 + ((pixels >> 8) & mask) * 40254 +
                        ((pixels >> 16) & mask) * 11966 + ones * ((16 << 16) + 32768);
  y[0] = uint8_t(luma >> 16);
  if (pair) y[1] = uint8_t(luma >> 48);
  return pixels;
}

inline void convertBgra420(const InputView &src, uint8_t *raw, const Geometry &g)
{
  const auto [offset, stride] = src.planes[0];
  for (unsigned row = 0; row < g.height; row += 2) {
    // Replicate the edge pixel when a chroma sample covers a partial 2x2 block.
    const unsigned nextRow = row + 1 < g.height ? 1 : 0;
    const auto *top = src.data + offset + row * stride;
    const auto *bottom = top + nextRow * stride;
    auto *yTop = raw + row * g.stride;
    auto *yBottom = yTop + nextRow * g.stride;
    auto *uv = raw + g.uvOffset + row / 2 * g.stride;
    for (unsigned x = 0; x < g.width; x += 2) {
      const bool pair = x + 1 < g.width;
      const uint64_t a = bgraPair(top + size_t(x) * 4, yTop + x, pair);
      const uint64_t b = bgraPair(bottom + size_t(x) * 4, yBottom + x, pair);
      // Sum B and R together in 16-bit lanes. Ignore alpha entirely.
      constexpr uint64_t rb = 0x00ff00ff00ff00ffull, greens = 0x0000ff000000ff00ull;
      const uint64_t br = (a & rb) + (b & rb), gr = (a & greens) + (b & greens);
      const uint32_t sums = uint32_t(br) + uint32_t(br >> 32);
      const int blue = sums & 0xffff, red = sums >> 16;
      const int green = (uint32_t(gr) + uint32_t(gr >> 32)) >> 8;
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
  if (!src.data || src.bytes > UINTPTR_MAX - uintptr_t(src.data) || !src.planes) return false;
  if (!tenBit && src.format == kBgra)
    return src.planeCount == 1 && bgraInputFits(src.planes[0], src.width, src.height, src.bytes);
  if (!tenBit && src.format == kf420) {
    if (src.planeCount != 3) return false;
    const InputPlane planes[] = {src.planes[0], src.planes[1], src.planes[2]};
    return planarInputFits(planes, src.width, src.height, src.bytes);
  }
  const bool p010 = isP010(src.format);
  return (p010 || src.format == k420v || src.format == k420f) && src.planeCount == 2 &&
         biPlanarInputFits(src.planes[0], src.planes[1], src.width, src.height, p010 ? 2 : 1, src.bytes);
}

inline void clearRawPadding(uint8_t *raw, const Geometry &g)
{
  const unsigned sampleBytes = g.tenBit ? 2 : 1;
  // Every active byte is written below. Clear only row tails and the gaps
  // after the last active samples (including the final page round-up).
  // planeFits bounds the last active byte, even for a short final row.
  for (unsigned i = 0; i < 2; ++i) {
    const size_t rows = i ? chromaSamples(g.height) : g.height;
    const size_t active = (i ? size_t(chromaSamples(g.width)) * 2 : g.width) * sampleBytes;
    uint8_t *out = raw + (i ? g.uvOffset : 0);
    if (active < g.stride)
      for (size_t row = 0; row + 1 < rows; ++row)
        memset(out + row * g.stride + active, 0, g.stride - active);
    auto *tail = out + (rows - 1) * g.stride + active;
    memset(tail, 0, raw + (i ? g.rawBytes : g.uvOffset) - tail);
  }
}

inline void convertRawRange(uint8_t *raw, const Geometry &g, uint32_t format, bool fullRange)
{
  if (fullRange != isFullRange(format)) {
    if (g.tenBit) scaleP010Range(raw, g, fullRange);
    else scale420Range(raw, g, fullRange);
  }
}

// Stage only active samples into Iris RAW, with independently checked source
// and destination strides. The source may end at its last active byte.
inline bool copyEncoderInput(const InputView &src, uint8_t *raw, size_t rawCapacity, const Geometry &g, bool fullRange)
{
  const unsigned sampleBytes = g.tenBit ? 2 : 1;
  if (src.width != g.width || src.height != g.height || !validEncoderInput(src, g.tenBit) ||
      !raw || rawCapacity < g.rawBytes || g.rawBytes > UINTPTR_MAX - uintptr_t(raw) ||
      overlaps(uintptr_t(src.data), src.bytes, uintptr_t(raw), g.rawBytes) ||
      g.uvOffset > g.rawBytes ||
      !planeFits(0, g.stride, g.height, uint64_t(g.width) * sampleBytes, g.uvOffset) ||
      !planeFits(g.uvOffset, g.stride, chromaSamples(g.height),
                 uint64_t(chromaSamples(g.width)) * 2 * sampleBytes, g.rawBytes)) return false;

  // Snapshot plane metadata before clearing the output, including its padding.
  InputPlane planes[3]{};
  for (unsigned i = 0; i < src.planeCount; ++i) planes[i] = src.planes[i];
  InputView input = src;
  input.planes = planes;
  clearRawPadding(raw, g);
  if (src.format == kBgra) convertBgra420(input, raw, g);
  else if (src.format == kf420) copyPlanarInput(input, raw, g);
  else copyBiPlanarInput(input, raw, g);
  convertRawRange(raw, g, src.format, fullRange);
  return true;
}

inline bool copyEncoderInput(const InputView &src, uint8_t *raw, size_t rawCapacity, const Geometry &g)
{
  return copyEncoderInput(src, raw, rawCapacity, g, isFullRange(src.format));
}

inline bool valid420v(const InputView &src)
{
  return (src.format == k420v || src.format == kX420) && validEncoderInput(src, src.format == kX420);
}

inline bool copy420v(InputView src, uint8_t *raw, size_t rawCapacity, const Geometry &g)
{
  return (src.format == k420v || src.format == kX420) && copyEncoderInput(src, raw, rawCapacity, g);
}

inline bool copy420v(InputView src, uint8_t *raw, size_t rawCapacity)
{
  Geometry g;
  return g.configure(src.width, src.height, CodecEncodeAvc, RcVbrCfr, src.format == kX420) &&
         copy420v(src, raw, rawCapacity, g);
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
  bool fullRange = false;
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
  void expectFullRange(bool full) { fullRange = full; }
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

    Nal *kept = keptScratch;
    unsigned count = 0, keptCount = 0;
    uint32_t total = 0, previousMb = 0;
    bool havePicture = false;
    avc::Picture first;
    avc::Config &incoming = incomingScratch;
    incoming = {};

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
        auto bounds = avc::kWide;
        bounds.level = levelIdcFor(AvcLevel60);
        if (havePicture || incoming.spsBytes || !reference || !avc::sps(p, n, incoming.s, bounds)) return {};
        const auto &s = incoming.s;
        if (bool(s.color & kColorFullRange) != fullRange || s.profile != profileIdc || s.level != levelIdc ||
            s.codedWidth != expected.codedWidth ||
            s.codedHeight != expected.codedHeight || s.width != expected.width || s.height != expected.height ||
            s.left || s.top)   // the sizes above leave right and bottom no choice: the padding to whole macroblocks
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
      } else if (type == 14) {   // a temporal layer's prefix (SVC): avc1 has no place for it, and its slice says all a decoder needs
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
  Nal keptScratch[MaxNals]{};
  avc::Config incomingScratch{};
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
