// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic NT36532E type-29 packets, with the made-up panel and pen of PenSynthetic.h in them.
#pragma once
#include "StylusFrame.h"
#include "PenSynthetic.h"
#include <algorithm>
#include <array>

namespace penfixture {
using namespace pianotouch::stylus;
using namespace pianotouch;

inline void writeLe(uint8_t *bytes, uint32_t value, unsigned count)
{
  for (unsigned i = 0; i < count; ++i) bytes[i] = uint8_t(value >> (8 * i));
}

constexpr size_t payloadBytes = kStylusPacketMin;
using PacketBytes = std::array<uint8_t, payloadBytes>;
using FrameBytes = std::array<uint8_t, kTransportBytes + payloadBytes>;

// The additive checksum's fields for a covered region ending at limit.
inline void putChecksum(uint8_t *p, size_t header, size_t limit)
{
  uint32_t sum = 0;
  for (size_t i = 20; i < limit; i += 2) sum += le16(p + i);
  const uint16_t expected = uint16_t(0u - sum);
  const uint32_t words = uint32_t((limit - 20) / 4);
  writeLe(p + header + 4, expected, 2);
  writeLe(p + header + 8, words, 4);
  writeLe(p + header + 12, uint16_t(~expected), 2);
  writeLe(p + header + 16, ~words, 4);
}

constexpr uint8_t kRateMode = 2;   // 240 Hz (kStylusRateHz)

// planes null: the arrays hold a pattern, for a test of the packet alone.
inline PacketBytes stylusPacket(const pensynthetic::Planes *planes = nullptr, uint8_t rate = kRateMode, uint8_t quarter = 1)
{
  PacketBytes p{};
  p[0] = 0xa5;
  p[24] = 4;
  p[48] = 60;
  p[49] = 40;
  p[56] = kStylusFrameType;
  p[61] = rate;
  writeLe(p.data() + 68, 1234, 2);   // not the tip's force
  p[71] = 12;
  p[72] = 40;
  p[73] = 60;
  p[74] = 8;
  p[75] = quarter;
  writeLe(p.data() + 76, kStylusQuarterBytes, 2);
  if (planes) {
    p[80] = planes->special;
    uint8_t *at = p.data() + kStylusPlanesOffset;
    for (const auto *plane : {&planes->tip40, &planes->tip60, &planes->ring40, &planes->ring60})
      for (int16_t v : *plane) {
        writeLe(at, uint16_t(v), 2);
        at += 2;
      }
  } else {
    for (size_t i = kStylusPlanesOffset; i < kStylusTrailerOffset; ++i) p[i] = uint8_t(i ^ 0x35);
  }
  putChecksum(p.data(), kStylusTrailerOffset, kStylusTrailerOffset);   // the pen trailer covers the arrays
  for (size_t i = kStylusTrailerOffset + 20; i < payloadBytes; ++i) p[i] = uint8_t(i);   // the hand quarter
  putChecksum(p.data(), 0, payloadBytes);   // the outer checksum covers everything
  return p;
}

// The burst of packet number `number` (the transport's counter at +2, outside both checksums).
inline FrameBytes stylusFrame(uint16_t number = 7, const pensynthetic::Planes *planes = nullptr)
{
  FrameBytes f{};
  auto packet = stylusPacket(planes);
  writeLe(packet.data() + 2, number, 2);
  std::copy(packet.begin(), packet.end(), f.begin() + ptrdiff_t(kTransportBytes));
  return f;
}

}  // namespace penfixture
