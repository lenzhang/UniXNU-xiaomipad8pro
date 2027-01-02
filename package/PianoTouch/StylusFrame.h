// SPDX-License-Identifier: BSD-2-Clause-Patent
// The NT36532E's type-29 frames: what they carry while the pen is scanned for, their two checksums, and their routing beside the
// fingers' frames. The four planes go to PenSolver.h.
#ifndef PIANO_TOUCH_STYLUS_FRAME_H
#define PIANO_TOUCH_STYLUS_FRAME_H

#include "Nt36532.h"
#include "TouchMatrix.h"
#include "PenSolver.h"
#include <stddef.h>

namespace pianotouch::stylus {

// A type-29 packet carries raw mutual-capacitance matrices plus metadata, not
// coordinates: PenSolver.h turns the four arrays into the point and tilt.
// Layout and checks follow the pinned reference
// decoder (nvt_stylus_frame.cpp) for this panel's geometry: 60 x 40 main-touch
// planes, 12 x 40 and 60 x 8 pen planes, four 480-element signed LE16 arrays,
// then a 20-byte pen checksum trailer and one 600-node quarter of the
// 2400-node hand matrix, which is not read. The LE16 at +68 is not the tip's
// force: that comes over Bluetooth (PenFrame.h PenForce).

constexpr uint8_t kStylusMarker = 0xa5;
constexpr uint8_t kStylusFrameType = 29;   // 0x1d; type 17 is not converted
constexpr size_t kStylusPacketMin = 5160;  // header + arrays + trailer + one hand quarter
constexpr size_t kPlaneNodes = 480, kStylusPlanesOffset = 100;
constexpr size_t kStylusTrailerOffset = kStylusPlanesOffset + 4 * kPlaneNodes * 2;
static_assert(kStylusTrailerOffset == 3940);
constexpr size_t kStylusQuarterNodes = 600, kStylusQuarterBytes = 2 * kStylusQuarterNodes;
constexpr uint8_t kStylusRateModes = 7;   // frame-rate mode +61: 0..6
constexpr uint16_t kStylusRateHz[kStylusRateModes] = {120, 180, 240, 360, 60, 480, 144};

enum class StylusReject : uint8_t { none, length, marker, type, geometry, quarter, rate, outerChecksum, trailerChecksum };

struct StylusFrameInfo {
  StylusReject reject = StylusReject::length;
  // +80, the panel's own word on the tip: not 0 while the pen is over the glass, 0 while it touches. Stock decides the contact by it alone,
  // for every pen (UPSTREAM, libtouchreport_alg.so); the solver's special_state, which steadies a weak pen.
  bool hover = false;
  uint16_t rate = 0;             // +61: the frames per second of its mode
  bool valid() const { return reject == StylusReject::none; }
};

// The reference's additive checksum over [20, 20 + count*4): the LE16 at
// header+4 is the additive complement, header+12 its complement and header+16
// the word-count complement; the region's end is bounded by requiredEnd..
// maximumEnd. Both the outer checksum (header 0) and the pen trailer's second
// checksum (header = kStylusTrailerOffset, whose extent must cover all four
// arrays but stop before its own checksum word) use it, always summing from
// the packet's own +20.
inline bool stylusChecksum(const uint8_t *p, size_t bytes, size_t header, size_t requiredEnd, size_t maximumEnd)
{
  if (!p || header > bytes || bytes - header < 20) return false;
  const uint32_t count = le32(p + header + 8);
  if (!count || count > 0x7fffffffu || count > (bytes - 20) / 4) return false;
  const size_t limit = 20 + size_t(count) * 4;
  if (limit < requiredEnd || limit > maximumEnd) return false;
  const uint16_t expected = le16(p + header + 4);
  if (le16(p + header + 12) != uint16_t(~expected) || le32(p + header + 16) != ~count) return false;
  uint32_t sum = 0;
  for (size_t i = 20; i < limit; i += 2) sum += le16(p + i);
  return uint16_t(0u - sum) == expected;
}

// Structural gate for one type-29 packet (the packet starts at frame +
// kTransportBytes; len is its payload size). It validates shape, geometry and
// both checksums, and never interprets the matrices.
inline bool parseStylusFrame(const uint8_t *p, size_t len, StylusFrameInfo &out)
{
  out = {};
  if (!p || len < kStylusPacketMin || len > kMaxPayload) return false;
  if (p[0] != kStylusMarker) {   // the framing byte sits outside both checksums
    out.reject = StylusReject::marker;
    return false;
  }
  if (p[56] != kStylusFrameType) {
    out.reject = StylusReject::type;
    return false;
  }
  // Metadata dims at +71..+74 (12 x 40 and 60 x 8 pen planes) and the
  // main-touch quarter geometry at +48/+49 (60 x 40).
  if (p[48] != 60 || p[49] != 40 || p[71] != 12 || p[72] != 40 || p[73] != 60 || p[74] != 8) {
    out.reject = StylusReject::geometry;
    return false;
  }
  if (p[75] < 1 || p[75] > 4 || le16(p + 76) != kStylusQuarterBytes) {
    out.reject = StylusReject::quarter;
    return false;
  }
  if (p[61] >= kStylusRateModes) {
    out.reject = StylusReject::rate;
    return false;
  }
  if (!stylusChecksum(p, len, 0, kStylusPacketMin, len)) {
    out.reject = StylusReject::outerChecksum;
    return false;
  }
  if (!stylusChecksum(p, len, kStylusTrailerOffset, kStylusTrailerOffset, kStylusTrailerOffset + 4)) {
    out.reject = StylusReject::trailerChecksum;
    return false;
  }
  out.rate = kStylusRateHz[p[61]];
  out.hover = p[80] != 0;
  out.reject = StylusReject::none;
  return true;
}

// The pen's own planes, copied out of the packet, where they lie at odd addresses. Eight kilobytes are too much for the
// frame thread's stack: PenInput holds them.
struct StylusPlanes {
  int16_t tip40[kPlaneNodes], tip60[kPlaneNodes], ring40[kPlaneNodes], ring60[kPlaneNodes];

  void read(const uint8_t *packet)
  {
    const uint8_t *p = packet + kStylusPlanesOffset;
    auto next = [&](int16_t (&plane)[kPlaneNodes]) {
      for (int16_t &v : plane) {
        v = int16_t(le16(p));
        p += 2;
      }
    };
    next(tip40);
    next(tip60);
    next(ring40);
    next(ring60);
  }
};

// Owned by the frame worker. A failure inside the pen packet must not revoke independent fingers.
struct StylusStream {
  uint32_t packets = 0, valid = 0, bad = 0;
  StylusFrameInfo info;   // the last fed packet's

  // The common transport already verified the outer sum and accepted +2. Feed::otherType with info.valid(): a frame of the pen.
  Feed feed(Matrix &matrix, const uint8_t *packet, uint32_t bytes)
  {
    info = {};
    if (!packet) return Feed::skipped;
    if (bytes < kPacketHeaderBytes || packet[56] != kStylusFrameType)
      return matrixFeed(matrix, packet, bytes);
    if (packetWords(packet, bytes) < (kPacketHeaderBytes - kChecksumPrefixBytes) / 4)
      return Feed::skipped;  // the checksum did not even cover the type
    ++packets;
    if (parseStylusFrame(packet, bytes, info)) ++valid;
    else ++bad;
    return Feed::otherType;
  }
};

}  // namespace pianotouch::stylus
#endif
