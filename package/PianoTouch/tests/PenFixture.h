// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared synthetic NT36532E packets from stylus_hid_host.cpp.
#pragma once
#include "StylusHidModel.h"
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

inline PacketBytes stylusPacket(uint8_t quarter = 1, uint16_t frameNo = 7, uint16_t rawPressure = 1234,
                                uint8_t distance = 0, uint8_t rate = 2, uint8_t scan = 4, uint8_t freq = 0)
{
  PacketBytes p{};
  p[0] = 0xa5;
  p[24] = scan;
  p[48] = 60;
  p[49] = 40;
  p[56] = kStylusFrameType;
  p[61] = rate;
  writeLe(p.data() + 66, frameNo, 2);
  writeLe(p.data() + 68, rawPressure, 2);
  p[71] = 12;
  p[72] = 40;
  p[73] = 60;
  p[74] = 8;
  p[75] = quarter;
  writeLe(p.data() + 76, kStylusQuarterBytes, 2);
  p[80] = distance;
  p[81] = freq;
  for (size_t i = 100; i < kStylusTrailerOffset; ++i) p[i] = uint8_t(i ^ 0x35);   // the four arrays
  putChecksum(p.data(), kStylusTrailerOffset, kStylusTrailerOffset);   // the pen trailer covers the arrays
  for (size_t i = kStylusTrailerOffset + 20; i < payloadBytes; ++i) p[i] = uint8_t(i);   // the hand quarter
  putChecksum(p.data(), 0, payloadBytes);   // the outer checksum covers everything
  return p;
}

inline FrameBytes stylusFrame(uint16_t number = 7, uint8_t quarter = 1)
{
  FrameBytes f{};
  auto packet = stylusPacket(quarter, number);
  writeLe(packet.data() + 2, number, 2);
  std::copy(packet.begin(), packet.end(), f.begin() + ptrdiff_t(kTransportBytes));
  return f;
}

}  // namespace penfixture
