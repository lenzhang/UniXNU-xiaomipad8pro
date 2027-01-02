// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once
#include "VTEncodeE2Wire.h"

namespace e2host {

struct EncoderSurfaceFixture {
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

  // What the kernel object reports of it (VTSurfaceModel.h); a packed picture is the main record.
  void describe(pianovideo::vtcontract::Surface &v) const {
    v.format = format;
    v.planes = planeCount == 1 ? 0 : uint32_t(planeCount);
    for (unsigned p = 0; p < planeCount; ++p)
      v.plane[p] = {p ? (size_t(width) + 1) / 2 : width, rows(p), planes[p].offset, planes[p].stride, 0,
                    planeCount == 1 ? 4u : bytesPerElement(p)};
  }

  uint16_t bytesPerElement(unsigned p) const {
    return (pianovideo::enc::isP010(format) ? 2 : 1) * (p && planeCount == 2 ? 2 : 1);
  }

  void checkRaw(const uint8_t *raw, const pianovideo::enc::Geometry &g, bool fullRange = false) const {
    // The encoder leaves out an odd last column and row; the copy alone takes odd pictures whole.
    assert((g.width == width || g.width == (width & ~1u)) && (g.height == height || g.height == (height & ~1u)));
    for (unsigned p = 0; p < 2; ++p) {
      const auto *dst = raw + (p ? g.uvOffset : 0);
      const size_t sampleBytes = g.tenBit ? 2 : 1;
      const size_t activeBytes = (p ? (size_t(g.width) + 1) / 2 * 2 : g.width) * sampleBytes, activeRows = p ? (g.height + 1) / 2 : g.height;
      for (size_t row = 0; row < activeRows; ++row) {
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
      assert(std::all_of(dst + activeRows * g.stride, raw + (p ? g.rawBytes : g.uvOffset),
                         [](uint8_t b) { return b == 0; }));
    }
  }
};

} // namespace e2host
