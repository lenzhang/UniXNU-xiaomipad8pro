// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once
#include "VTEncodeE2Wire.h"

namespace e2host {

struct EncoderSurfaceFixture {
  using Record = std::array<uint8_t, 0xc68>;
  static constexpr size_t Page = 16384;
  uint32_t width, height, format;
  size_t planeCount;
  pianovideo::enc::InputPlane planes[3]{};
  Bytes bytes;

  static size_t roundUp(size_t bytes, size_t alignment) {
    return (bytes + alignment - 1) / alignment * alignment;
  }

  size_t rows(unsigned p) const { return p ? (size_t(height) + 1) / 2 : height; }
  size_t rowBytes(unsigned p) const {
    const size_t sampleBytes = pianovideo::enc::isP010(format) ? 2 : 1;
    if (p) return (size_t(width) + 1) / 2 * (planeCount == 3 ? 1 : 2 * sampleBytes);
    return planeCount == 1 ? size_t(width) * 4 : width * sampleBytes;
  }
  size_t end(unsigned p) const {
    return planes[p].offset + (rows(p) - 1) * planes[p].stride + rowBytes(p);
  }
  size_t activeEnd() const {
    size_t bytes = 0;
    for (unsigned p = 0; p < planeCount; ++p) bytes = std::max(bytes, end(p));
    return bytes;
  }

  struct Color { uint8_t b, g, r, y, cb, cr; };
  static const Color &color(size_t row, size_t x) {
    static constexpr Color colors[] = {
      {0, 0, 255, 63, 102, 240}, {0, 255, 0, 173, 42, 26}, {255, 0, 0, 32, 240, 118},
      {255, 255, 255, 235, 128, 128}, {0, 0, 0, 16, 128, 128}
    };
    return colors[(x / 2 + 3 * (row / 2)) % std::size(colors)];
  }

  // packedOffset: where a packed picture starts inside its allocation (a planar picture's planes keep Page).
  EncoderSurfaceFixture(uint32_t w, uint32_t h, uint32_t f, size_t alignment, bool uvFirst = false,
                        bool finalRowOnly = false, const pianovideo::enc::Geometry *direct = nullptr,
                        size_t packedOffset = Page)
    : width(w), height(h), format(f), planeCount(f == pianovideo::enc::kBgra ? 1 : f == pianovideo::enc::kf420 ? 3 : 2) {
    size_t offset = planeCount == 1 ? packedOffset : Page;
    for (unsigned i = 0; i < planeCount; ++i) {
      const auto p = uvFirst ? (i + 1) % planeCount : i;
      planes[p] = {offset, roundUp(rowBytes(p) + p * alignment + 1, alignment)};
      offset = roundUp(end(p), Page);
    }
    if (direct) {
      assert(planeCount == 2);
      planes[0] = {Page, direct->stride};
      planes[1] = {Page + direct->uvOffset, direct->stride};
    }
    bytes.resize(direct ? Page + direct->rawBytes : finalRowOnly ? activeEnd() : roundUp(activeEnd() + 1, Page), 0xca);
    fill();
  }

  // The vtenc-probe's own record (06-vtenc-probe-12configs.log: "p0 1920x1080 1B r1920/128 @512 .. p1 960x540 2B
  // r1920/128 @2074112"): every plane packed behind the last with no padding and a row its own width, the picture `first`
  // bytes into its allocation, the allocation the picture's length rounded to a page. Not a layout the direct rung
  // takes (the first plane is not on a 4 KiB boundary); one the staged copy reads.
  static EncoderSurfaceFixture probe(uint32_t w, uint32_t h, uint32_t f, size_t first = 512) {
    EncoderSurfaceFixture s(w, h, f, 128);
    size_t offset = first;
    for (unsigned p = 0; p < s.planeCount; ++p) {
      s.planes[p] = {offset, s.rowBytes(p)};
      offset = s.end(p);
    }
    s.bytes.assign(roundUp(offset, Page), 0xca);
    s.fill();
    return s;
  }

  void fill() {
    for (unsigned p = 0; p < planeCount; ++p)
      for (size_t row = 0; row < rows(p); ++row) {
        auto *dst = bytes.data() + planes[p].offset + row * planes[p].stride;
        if (planeCount > 1) {
          for (size_t x = 0; x < rowBytes(p); ++x) dst[x] = uint8_t(17 * p + 11 * row + 3 * x);
        } else {
          for (size_t x = 0; x < width; ++x) {
            const auto &c = color(row, x);
            dst[4 * x] = c.b;
            dst[4 * x + 1] = c.g;
            dst[4 * x + 2] = c.r;
            dst[4 * x + 3] = uint8_t(row + x);
          }
        }
      }
  }

  static void put(Record &record, size_t at, uint64_t value, size_t length = 8) {
    memcpy(record.data() + at, &value, length);
  }

  Record record(uint32_t id) const {
    Record b{};
    put(b, 0, uintptr_t(bytes.data()));
    put(b, 0x18, id, 4);
    put(b, 0x20, bytes.size());
    put(b, 0x28, width);
    put(b, 0x30, height);
    put(b, 0x48, format, 4);
    if (planeCount == 1) {
      put(b, 0x38, planes[0].stride);
      put(b, 0x40, planes[0].offset);
    } else {
      put(b, 0x58, planeCount, 4);
      for (unsigned p = 0; p < planeCount; ++p) {
        const size_t at = 0x88 + p * 0x98;
        put(b, at, p ? (size_t(width) + 1) / 2 : width);
        put(b, at + 8, rows(p));
        put(b, at + 0x18, planes[p].offset);
        put(b, at + 0x20, planes[p].stride);
        put(b, at + 0x30, bytesPerElement(p) | 0x01010000, 4);
        b[at + 0x6d] = 0xa5;
      }
    }
    return b;
  }

  uint16_t bytesPerElement(unsigned p) const {
    return (pianovideo::enc::isP010(format) ? 2 : 1) * (p && planeCount == 2 ? 2 : 1);
  }

  void checkRaw(const uint8_t *raw, const pianovideo::enc::Geometry &g, bool fullRange = false) const {
    assert(g.width == width && g.height == height);
    for (unsigned p = 0; p < 2; ++p) {
      const auto *dst = raw + (p ? g.uvOffset : 0);
      const size_t sampleBytes = g.tenBit ? 2 : 1;
      const size_t activeBytes = (p ? (size_t(width) + 1) / 2 * 2 : width) * sampleBytes;
      for (size_t row = 0; row < rows(p); ++row) {
        for (size_t x = 0; x < activeBytes; ++x) {
          uint8_t expected = uint8_t(17 * p + 11 * row + 3 * x);
          if (planeCount == 2 && pianovideo::enc::isP010(format) != g.tenBit)
            expected = g.tenBit ? (x % 2 ? uint8_t(17 * p + 11 * row + 3 * (x / 2)) : 0)
                                : uint8_t(17 * p + 11 * row + 3 * (2 * x + 1));
          if (planeCount == 3 && p) expected = uint8_t(17 * (1 + x % 2) + 11 * row + 3 * (x / 2));
          if (format == pianovideo::enc::kBgra) {
            const auto &c = color(p ? 2 * row : row, x);
            expected = p ? (x % 2 ? c.cr : c.cb) : c.y;
          }
          const bool sourceFullRange = pianovideo::enc::isFullRange(format);
          if (sourceFullRange && !fullRange)
            expected = p ? uint8_t(16 + ((std::max(1, int(expected)) - 1) * 224 + 127) / 254)
                         : uint8_t(16 + (expected * 219 + 127) / 255);
          else if (fullRange && !sourceFullRange)
            expected = p ? uint8_t(1 + ((std::clamp(int(expected), 16, 240) - 16) * 254 + 112) / 224)
                         : uint8_t(((std::clamp(int(expected), 16, 235) - 16) * 255 + 109) / 219);
          assert(dst[row * g.stride + x] == expected);
        }
        assert(std::all_of(dst + row * g.stride + activeBytes, dst + (row + 1) * g.stride,
                           [](uint8_t b) { return b == 0; }));
      }
      assert(std::all_of(dst + rows(p) * g.stride, raw + (p ? g.rawBytes : g.uvOffset),
                         [](uint8_t b) { return b == 0; }));
    }
  }
};

} // namespace e2host
