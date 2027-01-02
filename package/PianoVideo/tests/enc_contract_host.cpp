// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all enc_contract_host.cpp -o /tmp/enc_contract_host && /tmp/enc_contract_host
#include "../VideoEncodeContract.h"
#include "AvcEncodeFixture.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <span>
#include <vector>

namespace {
using namespace pianovideo;
using namespace pianovideo::enc;
using Bytes = std::vector<uint8_t>;
using NalView = std::span<const uint8_t>;

using namespace encfixture;

constexpr uint8_t aud[] = {0x09, 0x10};
constexpr uint8_t filler[] = {0x0c, 0xff, 0x80};
// user_data_unregistered with a 16-byte UUID and an escaped 4-byte payload.
constexpr uint8_t sei[] = {0x06, 0x05, 0x14, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
                           0, 0, 3, 1, 2, 0x80};

Bytes annex(std::initializer_list<NalView> nals)
{
  Bytes bytes;
  for (const auto nal : nals) {
    const unsigned prefix = bytes.empty() ? 4 : 3;
    bytes.resize(bytes.size() + prefix - 1, 0);
    bytes.push_back(1);
    bytes.insert(bytes.end(), nal.begin(), nal.end());
  }
  return bytes;
}

void expectNals(std::span<const uint8_t> avcc, std::initializer_list<NalView> nals)
{
  for (const auto nal : nals) {
    assert(avcc.size() >= 4);
    const size_t length = size_t(avcc[0]) * 0x1000000 + size_t(avcc[1]) * 0x10000 + size_t(avcc[2]) * 0x100 + avcc[3];
    assert(length == nal.size() && length <= avcc.size() - 4);
    assert(std::equal(nal.begin(), nal.end(), avcc.begin() + 4));
    avcc = avcc.subspan(length + 4);
  }
  assert(avcc.empty());
}

void framing()
{
  auto idr = annex({aud, sps, pps, sei, idr0, idr1, filler});
  idr.insert(idr.begin(), 3, 0);   // extra leading_zero_8bits
  idr.resize(idr.size() + 4, 0);   // trailing_zero_8bits
  const auto delta = annex({p0, p1});
  constexpr size_t idrBytes = 12 + sizeof sei + sizeof idr0 + sizeof idr1;
  std::array<uint8_t, idrBytes + 1> out;
  out.fill(0xa5);
  AvcFraming encoder;
  assert(!encoder.writeAvcC(out.data(), out.size()));
  assert(!encoder.convert(delta.data(), delta.size(), out.data(), out.size()).bytes);
  assert(!encoder.convert(idr.data(), idr.size(), out.data(), idrBytes - 1).bytes);
  assert(!encoder.convert(idr.data(), idr.size(), idr.data(), idr.size()).bytes);
  assert(!encoder.writeAvcC(out.data(), out.size()));
  assert(std::all_of(out.begin(), out.end(), [](auto b) { return b == 0xa5; }));

  const auto frame = encoder.convert(idr.data(), idr.size(), out.data(), idrBytes);
  assert(frame.sync && frame.bytes == idrBytes && out.back() == 0xa5);
  expectNals({out.data(), frame.bytes}, {sei, idr0, idr1});

  Bytes expected{1, 0x64, 0, 50, 0xff, 0xe1, 0, 27};
  expected.insert(expected.end(), std::begin(sps), std::end(sps));
  expected.insert(expected.end(), {1, 0, 6});
  expected.insert(expected.end(), std::begin(pps), std::end(pps));
  expected.insert(expected.end(), {0xfd, 0xf8, 0xf8, 0});
  Bytes config(expected.size() + 1, 0xa5);
  assert(!encoder.writeAvcC(nullptr, config.size()));
  assert(!encoder.writeAvcC(config.data(), expected.size() - 1) && config.front() == 0xa5);
  assert(encoder.writeAvcC(config.data(), expected.size()) == expected.size());
  assert(config.back() == 0xa5 && std::equal(expected.begin(), expected.end(), config.begin()));
  avc::Config decoder;
  assert(!avc::config(config.data(), uint32_t(expected.size()), decoder));   // Existing decoder level ceiling.

  const auto p = encoder.convert(delta.data(), delta.size(), out.data(), out.size());
  assert(p.bytes && !p.sync);
  expectNals({out.data(), p.bytes}, {p0, p1});
  Bytes cabac(std::begin(p0), std::end(p0));
  cabac.insert(cabac.end(), {0, 0, 3});
  const auto padded = annex({cabac, p1});
  const auto paddingFrame = encoder.convert(padded.data(), padded.size(), out.data(), out.size());
  assert(paddingFrame.bytes && !paddingFrame.sync);
  expectNals({out.data(), paddingFrame.bytes}, {cabac, p1});
  auto repeated = encoder.convert(idr.data(), idr.size(), out.data(), out.size());
  assert(repeated.sync && repeated.bytes == idrBytes);
  const auto withoutHeaders = annex({idr0, idr1});
  repeated = encoder.convert(withoutHeaders.data(), withoutHeaders.size(), out.data(), out.size());
  assert(repeated.sync && repeated.bytes == 8 + sizeof idr0 + sizeof idr1);

  auto reject = [&](const Bytes &invalid) {
    out.fill(0xa5);
    assert(!encoder.convert(invalid.data(), invalid.size(), out.data(), out.size()).bytes);
    assert(std::all_of(out.begin(), out.end(), [](auto b) { return b == 0xa5; }));
    assert(encoder.writeAvcC(config.data(), expected.size()) == expected.size());
    assert(std::equal(expected.begin(), expected.end(), config.begin()));
  };
  for (auto malformed : {Bytes{}, Bytes{0}, Bytes{0, 0, 1}, Bytes{0, 0, 0, 1, 0x65},
                         Bytes{1, 0, 0, 1, 0x65, 0x80}, annex({sps, pps}), annex({sps, idr0}),
                         annex({pps, idr0}), annex({sps, sps, pps, idr0}), annex({pps, sps, idr0}),
                         annex({sps, pps, p0}), annex({idr0, sps, pps}), annex({idr0, p1}),
                         annex({idr1}), annex({idr0, idr0}), annex({p0, idr1}),
                         annex({p0, sei}), annex({aud, aud, p0}), annex({{}, p0}), annex({p0, {}})}) reject(malformed);
  for (Bytes badNal : {Bytes{0xe5, 0x88, 0x84, 0x80}, Bytes{0x65, 0x88},
                       Bytes{0x41, 0x9a, 0x3b, 0, 0, 2, 0x80}, Bytes{0x06, 5, 3, 0, 0, 3},
                       Bytes{0x41, 0x9a, 0x3b, 0, 0, 3, 4}, Bytes{0x06, 5, 8, 0x80},
                       Bytes{0x06, 0x80}, Bytes{0x09, 0x11}, Bytes{0x0c, 0x7f, 0x80}, Bytes{0x6d, 0x80}})
    reject(annex({badNal, p0}));
  for (size_t i = 0; i < sizeof sps; ++i) reject(annex({NalView(sps, i), pps, idr0}));
  for (size_t i = 0; i < sizeof pps; ++i) reject(annex({sps, NalView(pps, i), idr0}));

  Bytes changed(std::begin(sps), std::end(sps));
  changed[2] = 8;   // Syntax remains valid, but the installed configuration changed.
  avc::Sps parsed;
  assert(avc::sps(changed.data(), uint32_t(changed.size()), parsed, 50));
  reject(annex({changed, pps, idr0}));
  changed[3] = 42;
  reject(annex({changed, pps, idr0}));

  // Full Iris buffer with a single large slice and a three-byte start code.
  const size_t slot = enc::kAvc1080p.bitstreamBytes;
  assert(slot == 1568768 && AvcFraming::MaxAnnexB == enc::kWorst.bitstreamBytes);
  Bytes large(std::begin(idr0), std::end(idr0));
  large.resize(slot - 3, 0x80);
  Bytes maxInput{0, 0, 1};
  maxInput.insert(maxInput.end(), large.begin(), large.end());
  Bytes bigOut(AvcFraming::MaxAvcc, 0xa5);
  assert(!encoder.convert(maxInput.data(), maxInput.size(), bigOut.data(), slot).bytes);
  const auto largeFrame = encoder.convert(maxInput.data(), maxInput.size(), bigOut.data(), slot + 1);
  assert(largeFrame.sync && largeFrame.bytes == slot + 1 && bigOut[slot + 1] == 0xa5);
  expectNals({bigOut.data(), largeFrame.bytes}, {large});
  maxInput.push_back(0x80);
  assert(!encoder.convert(maxInput.data(), maxInput.size(), bigOut.data(), bigOut.size()).bytes);
  assert(!encoder.convert(idr.data(), SIZE_MAX, out.data(), out.size()).bytes);
  assert(!encoder.convert(idr.data(), idr.size(), nullptr, out.size()).bytes);

  Bytes many = annex({p0});
  const auto padding = annex({filler});
  for (unsigned i = 1; i < AvcFraming::MaxNals; ++i) many.insert(many.end(), padding.begin(), padding.end());
  assert(encoder.convert(many.data(), many.size(), out.data(), out.size()).bytes == sizeof p0 + 4);
  many.insert(many.end(), padding.begin(), padding.end());
  reject(many);
}

// Iris codes whole macroblocks and names the rest in the SPS, on the right as at the bottom (Linux iris_hfi_gen2_command.c,
// crop offsets of the bitstream port). Only the crop of the session's own size is its picture.
void cropping()
{
  const auto accepted = [](uint32_t width, uint32_t height, const uint8_t *set, size_t bytes) {
    Geometry g;
    assert(g.configure(width, height));
    AvcFraming encoder;
    encoder.expect(AvcHigh, Level50, g);
    const auto idr = annex({NalView(set, bytes), pps, idr0});
    Bytes out(idr.size() + 64);
    return encoder.convert(idr.data(), idr.size(), out.data(), out.size()).sync;
  };
  assert(accepted(1920, 1080, sps, sizeof sps) && accepted(1400, 934, sps1400, sizeof sps1400));
  for (const auto [width, height] : {std::pair{1408u, 934u}, {1400u, 944u}, {1402u, 934u}, {1398u, 934u}, {1400u, 932u}})
    assert(!accepted(width, height, sps1400, sizeof sps1400));
}

// Two temporal layers: a prefix NAL (type 14) before each slice says which one it is in. avc1 has no place for it.
void temporalLayerPrefix()
{
  const uint8_t prefix[] = {0x6e, 0xc0, 0x80, 0x07};
  const auto plain = annex({sps, pps, idr0}), layered = annex({sps, pps, prefix, idr0});
  AvcFraming a, b;
  Bytes one(plain.size() + 64), two(layered.size() + 64);
  const auto first = a.convert(plain.data(), plain.size(), one.data(), one.size());
  const auto second = b.convert(layered.data(), layered.size(), two.data(), two.size());
  assert(first.bytes && first.sync && second.sync && first.bytes == second.bytes && !memcmp(one.data(), two.data(), first.bytes));
}

void copyBiPlanar(uint32_t width, uint32_t height, bool uvFirst, bool tenBit = false)
{
  Geometry g;
  assert(g.configure(width, height, tenBit ? CodecEncodeHevc : CodecEncodeAvc, RcVbrCfr, tenBit));
  const size_t rowBytes = width * (tenBit ? 2 : 1);
  InputPlane planes[2]{{14, rowBytes + 60}, {20, rowBytes + 132}};
  const size_t yExtent = planes[0].stride * height, uvExtent = planes[1].stride * (height / 2);
  if (uvFirst) planes[0].offset = planes[1].offset + uvExtent;
  else planes[1].offset = planes[0].offset + yExtent + 29;
  Bytes src(std::max(planes[0].offset + yExtent, planes[1].offset + uvExtent), 0xee);
  auto sample = [](unsigned plane, size_t row, size_t col) { return uint8_t(17 * plane + 11 * row + 7 * col); };
  for (unsigned plane = 0; plane < 2; ++plane)
    for (size_t row = 0; row < (plane ? height / 2 : height); ++row)
      for (size_t col = 0; col < rowBytes; ++col)
        src[planes[plane].offset + row * planes[plane].stride + col] = sample(plane, row, col);

  Bytes out(g.rawBytes + 2, 0xa5);
  const InputView input{src.data(), src.size(), tenBit ? kX420 : k420v, width, height, planes, 2};
  assert(valid420v(input) && copyEncoderInput(input, out.data() + 1, g.rawBytes, g));
  Bytes expected(g.rawBytes, 0);
  for (size_t row = 0; row < height; ++row)
    for (size_t col = 0; col < rowBytes; ++col) expected[row * g.stride + col] = sample(0, row, col);
  for (size_t row = 0; row < height / 2; ++row)
    for (size_t col = 0; col < rowBytes; ++col) expected[g.uvOffset + row * g.stride + col] = sample(1, row, col);
  assert(out.front() == 0xa5 && out.back() == 0xa5);
  assert(std::equal(expected.begin(), expected.end(), out.begin() + 1));

  if (tenBit) {
    auto full = input;
    full.format = kXF20;
    assert(copyEncoderInput(full, out.data() + 1, g.rawBytes, g));
    assert(std::equal(expected.begin(), expected.end(), out.begin() + 1));
    assert(!copyEncoderInput(full, out.data() + 1, g.rawBytes - 1, g));
    auto word = [](const uint8_t *v) { return (v[0] >> 6) | (int(v[1]) << 2); };
    for (unsigned plane = 0; plane < 2; ++plane) {
      uint8_t *p = src.data() + planes[plane].offset;
      p[0] = p[1] = 0; p[2] = 0; p[3] = 128; p[4] = 192; p[5] = 255;
    }
    assert(copyEncoderInput(full, out.data() + 1, g.rawBytes, g, false));
    auto *y = out.data() + 1, *uv = y + g.uvOffset;
    assert(word(y) == 64 && word(y + 4) == 940);
    assert(word(uv) == 64 && word(uv + 2) == 512 && word(uv + 4) == 960);
    scaleP010Range(y, g, true);
    assert(word(y) == 0 && word(y + 4) == 1023);
    assert(word(uv) == 1 && word(uv + 2) == 512 && word(uv + 4) == 1023);
    assert(out.front() == 0xa5 && out.back() == 0xa5);
  }
  const auto unchanged = out;
  auto invalid = [&](auto corrupt) {
    auto view = input;
    InputPlane badPlanes[2]{planes[0], planes[1]};
    view.planes = badPlanes;
    corrupt(view, badPlanes);
    assert(!copy420v(view, out.data() + 1, g.rawBytes, g) && out == unchanged);
  };
  invalid([](auto &v, auto &) { v.format = 0x34323066; });   // 420f
  invalid([](auto &v, auto &) { v.format = 0x42475241; });   // BGRA
  invalid([](auto &v, auto &) { v.data = nullptr; });
  invalid([](auto &v, auto &) { v.planes = nullptr; });
  invalid([](auto &v, auto &) { v.bytes = 0; });
  invalid([&](auto &v, auto &p) { v.bytes -= p[uvFirst ? 0 : 1].stride - rowBytes + 1; });
  invalid([](auto &v, auto &p) { v.bytes = SIZE_MAX; p[0].offset = SIZE_MAX / 2; });
  invalid([](auto &v, auto &) { v.planeCount = 1; });
  invalid([](auto &v, auto &) { v.planeCount = SIZE_MAX; });
  invalid([](auto &v, auto &) { v.height = 0; });
  invalid([](auto &v, auto &) { ++v.width; });
  invalid([](auto &v, auto &) { v.width = UINT32_MAX - 1; });
  invalid([](auto &, auto &p) { p[1].offset = SIZE_MAX; });
  invalid([](auto &v, auto &p) { p[0].offset = v.bytes; });
  invalid([](auto &v, auto &p) { p[0].stride = v.width - 1; });
  invalid([](auto &v, auto &p) { p[1].stride = SIZE_MAX / (v.height / 2) + 1; });
  invalid([](auto &, auto &p) { p[1].offset = p[0].offset; });
  assert(!copy420v(input, out.data() + 1, g.rawBytes - 1, g) && out == unchanged);
  assert(!copy420v(input, nullptr, g.rawBytes, g));
  const auto original = src;
  assert(!copy420v(input, src.data() + 1, src.size() - 1, g) && src == original);
}

// Independent scalar reference for the packed luma arithmetic, replicated
// edges and chroma rounding. Neither alpha nor an adjacent lane may leak in.
void bgraEdges()
{
  constexpr unsigned w = 321, h = 241;
  Geometry g;
  assert(g.configure(w, h));
  const InputPlane plane{3, 4 * w + 8};
  Bytes src(plane.offset + (h - 1) * plane.stride + w * 4);
  uint32_t state = 1;
  for (auto &v : src) {
    state = 1664525 * state + 1013904223;
    v = uint8_t(state >> 24);
  }
  InputView view{src.data(), src.size(), kBgra, w, h, &plane, 1};
  Bytes raw(g.rawBytes, 0xa5), expected(g.rawBytes);
  assert(copyEncoderInput(view, raw.data(), raw.size(), g));
  for (unsigned y = 0; y < h; y += 2)
    for (unsigned x = 0; x < w; x += 2) {
      int b = 0, green = 0, r = 0;
      for (unsigned i = 0; i < 4; ++i) {
        const auto row = std::min(h - 1, y + i / 2), col = std::min(w - 1, x + i % 2);
        const auto *p = src.data() + plane.offset + row * plane.stride + 4 * col;
        b += p[0]; green += p[1]; r += p[2];
        expected[row * g.stride + col] = 16 + (4064 * p[0] + 40254 * p[1] + 11966 * p[2] + 32768) / 65536;
      }
      const auto uv = g.uvOffset + (y / 2) * g.stride + x;
      expected[uv] = ((128 << 18) + (1 << 17) - 6596 * r - 22188 * green + 28784 * b) / (1 << 18);
      expected[uv + 1] = ((128 << 18) + (1 << 17) + 28784 * r - 26145 * green - 2639 * b) / (1 << 18);
    }
  assert(raw == expected);
  --view.bytes;
  assert(!copyEncoderInput(view, raw.data(), raw.size(), g) && raw == expected);
}
} // namespace

int main()
{
  framing();
  cropping();
  temporalLayerPrefix();
  bgraEdges();
  copyBiPlanar(1920, 1080, false);
  copyBiPlanar(320, 240, true);
  copyBiPlanar(320, 240, false, true);
  std::puts("Encoder host contract PASS: AVC High/5.0 AVCC and stride-aware 420v and x420 copies");
}
