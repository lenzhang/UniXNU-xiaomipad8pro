// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native type-29 routing and offline fusion, aligned to the Piano reference
// contract (20261202-stylus/STYLUS-FOCUS-PEN-REA.md): Xiaomi Focus Pen (M80p)
// over BLE HID (pressure report 5, barrel usage report 2) fused with NT36532E
// SPI type-29 raw matrices (coordinates/tilt come from the solver, stage 3).
#ifndef PIANO_TOUCH_STYLUS_HID_MODEL_H
#define PIANO_TOUCH_STYLUS_HID_MODEL_H

#include "Nt36532.h"
#include "TouchMatrix.h"
#include <stddef.h>

namespace pianotouch::stylus {

// The kernel build has no <algorithm>: the smallest clamp, used everywhere below.
constexpr int32_t clampRange(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

constexpr uint8_t kTip = 1u << 0, kBarrel = 1u << 1, kEraser = 1u << 2,
                  kInvert = 1u << 3, kInRange = 1u << 4;
constexpr uint8_t kFlags = kTip | kBarrel | kEraser | kInvert | kInRange;
constexpr uint8_t kPenReportId = 1;
constexpr size_t kPenReportBytes = 11;
constexpr int32_t kXMax = kPanelW - 1, kYMax = kPanelH - 1;
constexpr int32_t kPressureMax = 8191, kTiltMax = 60;   // M80p BLE report-5 range; reference tilt limits

namespace detail {
constexpr uint8_t kDesktop = 0x01, kButtonPage = 0x09, kDigitizer = 0x0d, kPen = 0x02, kStylus = 0x20;
constexpr uint8_t kApplication = 1, kLogical = 2;
constexpr uint8_t kAbsolute = 0x02, kPadding = 0x03;
constexpr uint8_t kDegrees = 0x14;  // HID English Rotation, length exponent 1

struct Input {
  uint8_t page, usages[5], bits, count, unit;
  int32_t min, max;
};

// Input groups in wire order, starting immediately after the report ID. The
// second barrel uses the Button page (usage 2 maps to tablet buttonMask bit 2):
// SecondaryBarrelSwitch 0x5b has no macOS SDK constant (b12's mapping note), so
// a minimal descriptor avoids it.
constexpr Input kInputs[] = {
  {kDigitizer, {0x42, 0x44, 0x45, 0x3c, 0x32}, 1, 5, 0, 0, 1}, // tip, barrel, eraser, invert, range
  {kDigitizer, {}, 1, 3, 0, 0, 1},
  {kDesktop, {0x30}, 16, 1, 0, 0, kXMax},
  {kDesktop, {0x31}, 16, 1, 0, 0, kYMax},
  {kDigitizer, {0x30}, 16, 1, 0, 0, kPressureMax},
  {kDigitizer, {0x3d, 0x3e}, 8, 2, kDegrees, -kTiltMax, kTiltMax},
  {kButtonPage, {0x02}, 1, 2, 0, 0, 2},   // button usage 2 (+ the auto-incremented 3), second barrel
  {kButtonPage, {}, 1, 6, 0, 0, 1},       // pad the last byte with constant bits
};
constexpr size_t kInputCount = sizeof(kInputs) / sizeof(kInputs[0]);
constexpr size_t kMaxDescriptorBytes = 256;

constexpr size_t reportBits()
{
  size_t bits = 8;  // report ID
  for (const auto &input : kInputs) bits += input.bits * input.count;
  return bits;
}
static_assert(reportBits() == kPenReportBytes * 8);

// Interpret the sign at the encoded width before narrowing.
constexpr int64_t signedValue(uint32_t v, unsigned bytes)
{
  const int64_t modulus = int64_t{1} << (bytes * 8);
  return v >= modulus / 2 ? v - modulus : v;
}
}  // namespace detail

struct PenDescriptor {
  uint8_t bytes[detail::kMaxDescriptorBytes] = {};
  size_t length = 0;
};

constexpr PenDescriptor makePenDescriptor()
{
  using namespace detail;
  PenDescriptor d;
  auto item = [&](uint8_t tag, int32_t value, unsigned size = 1) {
    d.bytes[d.length++] = uint8_t(tag | size);
    for (unsigned i = 0; i < size; ++i) d.bytes[d.length++] = uint8_t(uint32_t(value) >> (8 * i));
  };
  item(0x04, kDigitizer);
  item(0x08, kPen);
  item(0xa0, kApplication);
  item(0x84, kPenReportId);
  item(0x08, kStylus);
  item(0xa0, kLogical);
  uint8_t page = kDigitizer;
  for (const auto &input : kInputs) {
    if (page != input.page) {
      page = input.page;
      item(0x04, page);
    }
    const bool padding = input.usages[0] == 0;
    if (!padding)
      for (unsigned i = 0; i < input.count && input.usages[i]; ++i) item(0x08, input.usages[i]);
    item(0x14, input.min);
    item(0x24, input.max, input.max > 127 ? 2 : 1);
    item(0x64, input.unit);
    item(0x74, input.bits);
    item(0x94, input.count);
    item(0x80, padding ? kPadding : kAbsolute);
  }
  item(0xc0, 0, 0);
  item(0xc0, 0, 0);
  return d;
}

// Verify the Pen/Stylus short-item schema and the layout consumed by the codec.
// Equivalent item widths are accepted. Additional reports, fields and collections
// are outside this descriptor's contract.
constexpr bool validatePenDescriptor(const uint8_t *data, size_t len)
{
  using namespace detail;
  if (!data || len > kMaxDescriptorBytes) return false;
  uint32_t page = 0, size = 0, count = 0, unit = 0, id = 0;
  struct Usage { uint32_t page, id; };
  Usage usages[5] = {};
  size_t used = 0, group = 0;
  int64_t min = 0, max = 0;
  unsigned depth = 0;
  for (size_t i = 0; i < len;) {
    const uint8_t prefix = data[i++];
    const unsigned bytes = (prefix & 3) == 3 ? 4 : prefix & 3;
    if (bytes > len - i) return false;
    const uint8_t tag = prefix & 0xfc;
    if (tag == 0xc0) {
      if (bytes || used || !depth || group != kInputCount) return false;
      if (--depth == 0) return i == len;
      continue;
    }
    if (!bytes) return false;
    uint32_t v = 0;
    for (unsigned b = 0; b < bytes; ++b) v |= uint32_t(data[i++]) << (8 * b);
    switch (tag) {
    case 0x04: page = v; break;
    case 0x14: min = signedValue(v, bytes); break;
    case 0x24: max = min < 0 ? signedValue(v, bytes) : v; break;
    case 0x64: unit = v; break;
    case 0x74: size = v; break;
    case 0x84:
      if (id || v != kPenReportId) return false;
      id = v;
      break;
    case 0x94: count = v; break;
    case 0x08:
      if (used == sizeof(usages) / sizeof(usages[0])) return false;
      // A four-byte Usage item carries its own page.
      usages[used++] = bytes == 4 ? Usage{v >> 16, v & 0xffff} : Usage{page, v};
      break;
    case 0xa0:
      if (group || depth >= 2 || used != 1 || usages[0].page != kDigitizer) return false;
      if (depth == 0 && (v != kApplication || usages[0].id != kPen)) return false;
      if (depth == 1 && (v != kLogical || usages[0].id != kStylus)) return false;
      ++depth;
      used = 0;
      break;
    case 0x80: {
      if (depth != 2 || !id || group == kInputCount) return false;
      const Input &input = kInputs[group++];
      const bool padding = input.usages[0] == 0;
      // One Usage may cover several fields (the Button row declares usage 2
      // with count 2; HID applies it to the first and increments the rest).
      if (padding ? used != 0 : !used || used > input.count) return false;
      if (size != input.bits || count != input.count || min != input.min || max != input.max ||
          unit != input.unit || v != (padding ? kPadding : kAbsolute)) return false;
      for (size_t u = 0; u < used; ++u)
        if (usages[u].page != input.page || usages[u].id != input.usages[u]) return false;
      used = 0;
      break;
    }
    default: return false;
    }
  }
  return false;
}

constexpr PenDescriptor kPenDescriptor = makePenDescriptor();
static_assert(validatePenDescriptor(kPenDescriptor.bytes, kPenDescriptor.length));

struct PenAxes {
  uint8_t flags = 0;
  uint8_t buttons = 0;   // bit 0: the second (upper) barrel — Button page usage 2
  int32_t pressure = 0, tiltX = 0, tiltY = 0;
};

struct PanelPoint { int32_t x = 0, y = 0; };

struct PenSample {
  PanelPoint point;
  PenAxes axes;
};

namespace detail {
constexpr bool validAxes(const PenAxes &a)
{
  if (a.flags & ~kFlags) return false;
  if (a.buttons > 1) return false;   // only the second barrel's Button bit exists
  if (!(a.flags & kInRange)) return !a.flags && !a.buttons && !a.pressure && !a.tiltX && !a.tiltY;
  return a.pressure >= 0 && a.pressure <= kPressureMax &&
         ((a.flags & (kTip | kEraser)) || a.pressure == 0) &&
         a.tiltX >= -kTiltMax && a.tiltX <= kTiltMax && a.tiltY >= -kTiltMax && a.tiltY <= kTiltMax;
}

inline PenAxes decodeAxes(uint8_t flags, uint8_t buttons, const uint8_t *data)
{
  return {flags, buttons, le16(data), int32_t(signedValue(data[2], 1)), int32_t(signedValue(data[3], 1))};
}

inline void put16(uint8_t *out, int32_t value)
{
  out[0] = uint8_t(value);
  out[1] = uint8_t(uint32_t(value) >> 8);
}
}  // namespace detail

// Device-scaled position stays in panel axes for display mapping. Only
// signed tilt follows the desktop rotation here.
inline PenSample mapPen(PenSample sample, uint32_t degrees)
{
  sample.point.x = clampRange(sample.point.x, 0, kXMax);
  sample.point.y = clampRange(sample.point.y, 0, kYMax);
  PenAxes &a = sample.axes;
  a.flags &= kFlags;
  a.buttons &= 1;
  if (!(a.flags & kInRange)) {
    a = {};
    return sample;  // keep the last position in a release
  }
  a.pressure = (a.flags & (kTip | kEraser)) ? clampRange(a.pressure, 0, kPressureMax) : 0;
  const int32_t tx = clampRange(a.tiltX, -kTiltMax, kTiltMax);
  const int32_t ty = clampRange(a.tiltY, -kTiltMax, kTiltMax);
  switch (degrees) {
  case 90:  a.tiltX = -ty; a.tiltY = tx; break;
  case 180: a.tiltX = -tx; a.tiltY = -ty; break;
  case 270: a.tiltX = ty; a.tiltY = -tx; break;
  default:  a.tiltX = tx; a.tiltY = ty; break;
  }
  return sample;
}

// USB report: ID, five switch bits with zero padding, X/Y/pressure LE16, signed
// 8-bit X/Y tilt, then the Button-page byte (bit 0: the second barrel, the rest
// constant zero). Capacity may include room for following reports.
inline bool packPenReport(PenSample sample, uint32_t degrees, uint8_t *out, size_t capacity)
{
  if (!out || capacity < kPenReportBytes) return false;
  sample = mapPen(sample, degrees);
  out[0] = kPenReportId;
  out[1] = sample.axes.flags;
  detail::put16(out + 2, sample.point.x);
  detail::put16(out + 4, sample.point.y);
  detail::put16(out + 6, sample.axes.pressure);
  out[8] = uint8_t(sample.axes.tiltX);
  out[9] = uint8_t(sample.axes.tiltY);
  out[10] = sample.axes.buttons;
  return true;
}

inline bool decodePenReport(const uint8_t *data, size_t len, PenSample &out)
{
  // The decoded position is in descriptor coordinates before display rotation.
  if (!data || len < kPenReportBytes || data[0] != kPenReportId) return false;
  const PenSample p{{le16(data + 2), le16(data + 4)}, detail::decodeAxes(data[1], data[10] & 1, data + 6)};
  if (p.point.x > kXMax || p.point.y > kYMax || (data[10] & ~uint8_t{1}) || !detail::validAxes(p.axes)) return false;
  out = p;
  return true;
}

// Model envelope only: opcode + handle + report. The discovery record
// determines whether the ID is carried in-band or supplied separately.
// Never infer framing from a pressure byte that happens to equal an ID.
// Confirm framing and ownership against the M80p Report Map before use.
// In the reference reader report 5 carries the tip pressure — 15 bytes
// including the ID, LE16 at +1, accepted range 0..kPressureMax; the remaining
// 12 bytes are reserved and not decoded (no invented tilt/position fields).
// Report 2 carries the barrel usage byte — 2 bytes including the ID: 0x4e is
// the first (lower) barrel, 0x4b the second (upper), 0 none. P81c's 0x6e
// squeeze belongs to another product and is rejected here.
constexpr uint8_t kInputReport = 1, kAttNotification = 0x1b;
constexpr uint8_t kPressureReportId = 5, kButtonsReportId = 2;
constexpr size_t kPressureReportBytes = 15, kButtonsReportBytes = 2;
constexpr size_t kAttHeaderBytes = 3;   // opcode, value handle LE16
constexpr uint8_t kBarrelLowerUsage = 0x4e, kBarrelUpperUsage = 0x4b;
constexpr uint8_t kBarrelLower = 1u << 0, kBarrelUpper = 1u << 1;

enum class ReportId : uint8_t { inBand, separate };
struct HogpReport {
  uint16_t handle = 0;  // discovered Report characteristic value handle
  uint8_t id = 0, type = 0;
  ReportId framing = ReportId::inBand;
};

inline const uint8_t *hogpValue(const HogpReport &report, const uint8_t *data, size_t len,
                                uint8_t expectedId, size_t valueBytes)
{
  if (!data || len < kAttHeaderBytes || report.id != expectedId || report.type != kInputReport ||
      !report.handle || data[0] != kAttNotification || le16(data + 1) != report.handle) return nullptr;
  size_t offset = kAttHeaderBytes;
  if (report.framing == ReportId::inBand) {
    if (len == offset || data[offset] != expectedId) return nullptr;
    ++offset;
  }
  return len - offset >= valueBytes ? data + offset : nullptr;
}

// BLE report 5 -> the tip pressure (0..kPressureMax; larger is rejected).
inline bool decodePressureNotification(const HogpReport &report, const uint8_t *data, size_t len, int32_t &pressure)
{
  const auto *p = hogpValue(report, data, len, kPressureReportId, kPressureReportBytes - 1);
  if (!p) return false;
  const int32_t value = le16(p);
  if (value > kPressureMax) return false;
  pressure = value;
  return true;
}

// BLE report 2 -> the raw barrel bits (kBarrelLower / kBarrelUpper).
inline bool decodeButtonsNotification(const HogpReport &report, const uint8_t *data, size_t len, uint8_t &barrels)
{
  const auto *p = hogpValue(report, data, len, kButtonsReportId, kButtonsReportBytes - 1);
  if (!p) return false;
  switch (p[0]) {
  case 0: barrels = 0; return true;
  case kBarrelLowerUsage: barrels = kBarrelLower; return true;
  case kBarrelUpperUsage: barrels = kBarrelUpper; return true;
  default: return false;
  }
}

// --- NT36532E type-29 pen frames -----------------------------------------------------------
// A type-29 packet carries raw mutual-capacitance matrices plus metadata, not
// coordinates: the solver (stage 3, private M80p calibration) turns the four
// arrays into the point and tilt. Layout and checks follow the pinned reference
// decoder (nvt_stylus_frame.cpp) for this panel's geometry: 60 x 40 main-touch
// planes, 12 x 40 and 60 x 8 pen planes, four 480-element signed LE16 arrays,
// then a 20-byte pen checksum trailer and one 600-node quarter of the
// 2400-node hand matrix. The LE16 at +68 (raw_pressure) is a diagnostic only —
// only the report-5 fixture can supply force in this model.

constexpr uint8_t kStylusMarker = 0xa5;
constexpr uint8_t kStylusFrameType = 29;   // 0x1d; type 17 is not converted
constexpr size_t kStylusPacketMin = 5160;  // header + arrays + trailer + one hand quarter
constexpr size_t kStylusTrailerOffset = 3940;
constexpr size_t kStylusQuarterNodes = 600, kStylusQuarterBytes = 2 * kStylusQuarterNodes;
constexpr uint8_t kStylusRateModes = 7;   // frame-rate mode +61: 0..6
constexpr uint16_t kStylusRateHz[kStylusRateModes] = {120, 180, 240, 360, 60, 480, 144};

enum class StylusReject : uint8_t { none, length, marker, type, geometry, quarter, outerChecksum, trailerChecksum };

struct StylusFrameInfo {
  StylusReject reject = StylusReject::length;
  uint8_t scanMode = 0;          // +24: mode 4 is the special-metadata flag
  uint8_t rateMode = 0;          // +61, see kStylusRateHz
  uint8_t quarter = 0;           // +75: the hand quarter carried, 1..4
  uint8_t rawDistance = 0;       // +80: special state / hover presence
  uint16_t frameNo = 0;          // +66: the pen frame counter
  uint16_t rawPressure = 0;      // +68: diagnostic, never authoritative force
  int8_t frequencyRequest = -1;  // +81: bounded encoding, 0..63 with low nibble <= 3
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
  out.quarter = p[75];
  if (out.quarter < 1 || out.quarter > 4 || le16(p + 76) != kStylusQuarterBytes) {
    out.reject = StylusReject::quarter;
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
  out.scanMode = p[24];
  out.rateMode = p[61];
  out.frameNo = le16(p + 66);
  out.rawPressure = le16(p + 68);
  out.rawDistance = p[80];
  const uint8_t freq = p[81];
  out.frequencyRequest = freq <= 63 && (freq & 15) <= 3 ? int8_t(freq) : int8_t(-1);
  out.reject = StylusReject::none;
  return true;
}

// Owned by the frame worker. A verified type-29 packet establishes only
// that the controller supplied pen planes. Keep no handwriting, hand data
// or BLE identity. Quarter coverage describes observations, never a hand
// snapshot. In particular, it cannot make a finger or open proximity.
struct StylusStream {
  uint32_t packets = 0, valid = 0, repeated = 0, badTrailer = 0;
  FrameSequence planes;
  unsigned quarters = 0;

  void lost()
  {
    planes = {};
    quarters = 0;
  }

  // The common transport already verified the outer sum and accepted +2.
  // A failure inside the pen packet must not revoke independent fingers.
  // The counter at +66 is distinct from the finger frame number at +28.
  Feed feed(Matrix &matrix, const uint8_t *packet, uint32_t bytes)
  {
    if (!packet) return Feed::skipped;
    if (bytes < kPacketHeaderBytes || packet[56] != kStylusFrameType)
      return matrixFeed(matrix, packet, bytes);
    if (packetWords(packet, bytes) < (kPacketHeaderBytes - kChecksumPrefixBytes) / 4)
      return Feed::skipped;  // the checksum did not even cover the type
    ++packets;
    StylusFrameInfo info;
    if (!parseStylusFrame(packet, bytes, info)) {
      if (info.reject == StylusReject::trailerChecksum) ++badTrailer;
    } else {
      ++valid;
      if (planes.duplicate(info.frameNo)) ++repeated;
      planes = {info.frameNo, true};
      quarters |= 1u << (info.quarter - 1);
    }
    return Feed::otherType;
  }
};

// A stale packet may still be present after a controller reset. Check the
// transport before trusting either checksum or the frame counter.
inline bool readStylusFrame(const uint8_t *frame, size_t len, StylusFrameInfo &info)
{
  info = {};
  return len <= kMaxFrame && frameKind(frame, uint32_t(len)) == FrameKind::data &&
         parseStylusFrame(frame + kTransportBytes, len - kTransportBytes, info);
}

// Caller-owned storage for offline calibration work. The hand slice is just
// one quarter, never a complete finger snapshot or a source of pen position.
constexpr size_t kPlaneNodes = 480;
struct StylusMatrices {
  StylusFrameInfo info;
  int16_t tip40[kPlaneNodes], tip60[kPlaneNodes], ring40[kPlaneNodes], ring60[kPlaneNodes];
  int16_t hand[kStylusQuarterNodes];
};
static_assert(100 + 4 * kPlaneNodes * 2 == kStylusTrailerOffset);
static_assert(kStylusTrailerOffset + 20 + kStylusQuarterBytes == kStylusPacketMin);

inline bool decodeStylusMatrices(const uint8_t *frame, size_t len, StylusMatrices &out)
{
  if (!readStylusFrame(frame, len, out.info)) return false;
  const uint8_t *p = frame + kTransportBytes + 100;
  auto plane = [&](auto &nodes) {
    for (int16_t &v : nodes) {
      v = int16_t(le16(p));
      p += 2;
    }
  };
  plane(out.tip40);
  plane(out.tip60);
  plane(out.ring40);
  plane(out.ring60);
  p += 20;   // skip the validated checksum trailer
  plane(out.hand);
  return true;
}

// Offline only. Each binding describes one connection and console session.
// The owner assigns a new epoch on reconnect, wake or user change. Times
// are source receipt and dispatch on the same wrapping millisecond clock.
struct PenBinding {
  uint64_t epoch;
  HogpReport force, usage;
};
struct PenStamp {
  uint64_t epoch, received;
};
enum class Tool : uint8_t { unknown, nib, rubber };
struct PenSolution {
  uint16_t frameNo;
  PanelPoint point;
  int32_t tiltX, tiltY;
  Tool tool;
  bool inRange;
  bool tiltValid = false;
};

// Piano reference solver output, in portrait hundredths of a pixel.
// Only a calibrated tip solution may supply coordinates. The ring can
// disappear independently. Neither axis uses the finger calibration.
struct PortraitTilt { int32_t x, y; };
inline PenSolution m80pSolution(uint16_t frameNo, bool coordinatesValid, int32_t portraitX,
                                int32_t portraitY, const PortraitTilt *ring)
{
  constexpr int32_t units = 100, xMax = kPanelH * units - 1, yMax = kPanelW * units - 1;
  if (!coordinatesValid || portraitX < 0 || portraitX > xMax || portraitY < 0 || portraitY > yMax)
    return {frameNo, {}, 0, 0, Tool::nib, false};
  const PanelPoint xy{portraitY / units, (xMax - portraitX) / units};
  if (!ring) return {frameNo, xy, 0, 0, Tool::nib, true};
  return {frameNo, xy, clampRange(ring->y, -kTiltMax, kTiltMax),
          -clampRange(ring->x, -kTiltMax, kTiltMax), Tool::nib, true, true};
}

// Proximity changes surround the tablet points. Tool identity survives a
// neutral release. No mouse, keyboard or OS event is generated here.
enum class Phase : uint8_t { arrive, hover, down, drag, up, depart };
struct PenChange {
  Phase phase;
  Tool tool;
  uint8_t report[kPenReportBytes];
  // An up on loss and an absent ring use zero on the wire. Keep
  // missing inputs distinct from measured zero in the replay.
  bool tiltValid, pressureValid;
};
struct PenUpdate {
  // At most old up/depart and new arrive/point.
  PenChange changes[4]{};
  unsigned count = 0;
};

class PenFusion {
public:
  PenFusion(PenBinding binding, uint32_t maxAgeMs, uint32_t rotation = 0)
    : binding_(binding), age_(maxAgeMs ? maxAgeMs : 1), rotation_(rotation) {}

  // No coordinates are inferred from the packet. A missing solution or
  // explicit lift on a new frame removes any previous point immediately.
  PenUpdate panelFrame(uint64_t now, PenStamp stamp, const uint8_t *frame, size_t len, const PenSolution *solution)
  {
    PenUpdate out;
    if (stamp.epoch != binding_.epoch || closed_) return out;
    if (!fresh(now, stamp)) return poll(now);
    StylusFrameInfo info;
    if (!readStylusFrame(frame, len, info)) {
      if (len > kMaxFrame || frameKind(frame, uint32_t(len)) != FrameKind::watchdog) return poll(now);
      if (advance(now, out, true)) finish(out);
      return out;
    }
    const uint16_t counter = le16(frame + kTransportBytes + 2);
    // +2 orders transport packets. +66 identifies the solver answer,
    // but its step and reset cadence are not a second transport contract.
    if (!transport_.forward(counter) || planes_.duplicate(info.frameNo) ||
        (near() && earlier(stamp.received, pointTime_))) return poll(now);
    if (!advance(now, out, true) || !fresh(now, stamp)) return out;
    transport_ = {counter, true};
    planes_ = {info.frameNo, true};
    if (!solution || solution->frameNo != info.frameNo || !solution->inRange ||
        (solution->tool != Tool::nib && solution->tool != Tool::rubber) ||
        solution->point.x < 0 || solution->point.x > kXMax || solution->point.y < 0 || solution->point.y > kYMax) {
      finish(out);
      return out;
    }
    if (near() && tool_ != solution->tool) finish(out);
    const bool entering = !near();
    pointTime_ = stamp.received;
    tool_ = solution->tool;
    tiltValid_ = solution->tiltValid;
    sample_ = {solution->point, {kInRange, 0, 0, tiltValid_ ? solution->tiltX : 0, tiltValid_ ? solution->tiltY : 0}};
    if (entering) append(out, Phase::arrive);
    // One report per distinct matrix. Drop expired samples without ever
    // refreshing their age from a later SPI timestamp.
    while (count_) {
      const Force f = queue_[head_];
      if (earlier(pointTime_, f.time)) break;  // wait for a contemporaneous or later point
      head_ = (head_ + 1) % kQueue;
      --count_;
      if (now - f.time >= age_) continue;
      force_ = f;
      haveForce_ = true;
      break;
    }
    point(out);
    return out;
  }

  PenUpdate pressure(uint64_t now, PenStamp stamp, const uint8_t *data, size_t len)
  {
    PenUpdate out;
    int32_t value = 0;
    if (!acceptTime(now, stamp, out) || !decodePressureNotification(binding_.force, data, len, value) ||
        !lastForce_.accept(stamp.received, value)) return out;
    if (count_ == kQueue) {
      head_ = (head_ + 1) % kQueue;
      --count_;
    }
    queue_[(head_ + count_) % kQueue] = {stamp.received, value};
    ++count_;
    return out;
  }

  PenUpdate buttons(uint64_t now, PenStamp stamp, const uint8_t *data, size_t len)
  {
    PenUpdate out;
    uint8_t bits = 0;
    if (!acceptTime(now, stamp, out) || !decodeButtonsNotification(binding_.usage, data, len, bits) ||
        !lastUsage_.accept(stamp.received, bits)) return out;
    const bool changed = bits != barrels_;
    barrels_ = bits;
    if (near() && changed) point(out);
    return out;
  }

  PenUpdate poll(uint64_t now)
  {
    PenUpdate out;
    advance(now, out);
    return out;
  }

  // Disconnect, sleep, detach and user change terminate the binding even
  // when an older notification arrives after a newer panel sample.
  PenUpdate disconnect()
  {
    PenUpdate out;
    closed_ = true;
    finish(out);
    return out;
  }

private:
  static bool earlier(uint64_t a, uint64_t b) { return (a - b) >> 63; }
  struct History {
    uint64_t time = 0;
    int32_t value = 0;
    bool seen = false;
    bool accept(uint64_t t, int32_t v)
    {
      if (seen && (earlier(t, time) || (time == t && value == v))) return false;
      *this = {t, v, true};
      return true;
    }
  };
  bool near() const { return tool_ != Tool::unknown; }

  bool acceptTime(uint64_t now, PenStamp stamp, PenUpdate &out)
  {
    return stamp.epoch == binding_.epoch && advance(now, out) && fresh(now, stamp);
  }

  bool fresh(uint64_t now, PenStamp stamp) const
  {
    return now - stamp.received < age_ && (!ended_ || !earlier(stamp.received, endTime_));
  }

  bool advance(uint64_t now, PenUpdate &out, bool replacingPoint = false)
  {
    if (closed_ || (started_ && earlier(now, now_))) return false;
    started_ = true;
    now_ = now;
    if (near() && now - pointTime_ >= age_) {
      finish(out);
      return true;
    }
    const bool expireUsage = barrels_ && now - lastUsage_.time >= age_;
    const bool expireForce = haveForce_ && now - force_.time >= age_;
    if (expireUsage) barrels_ = 0;
    const bool releaseTip = expireForce && force_.value;
    if (expireForce) {
      haveForce_ = false;
      force_ = {};
    }
    // A new matrix commits all axes together. Keep the previous tip
    // state until point() sees the replacement force or finish() lifts it.
    // Otherwise expiry followed by fresh force would split one stroke.
    if (!replacingPoint && near() && (expireUsage || releaseTip)) point(out);
    return true;
  }

  void append(PenUpdate &out, Phase phase) const
  {
    if (out.count >= sizeof out.changes / sizeof out.changes[0]) return;
    PenChange &change = out.changes[out.count++];
    change.phase = phase;
    change.tool = tool_;
    change.tiltValid = tiltValid_ && phase != Phase::depart;
    change.pressureValid = haveForce_;
    packPenReport(sample_, rotation_, change.report, sizeof change.report);
  }

  void point(PenUpdate &out)
  {
    PenAxes &a = sample_.axes;
    a.flags = kInRange;
    if (tool_ == Tool::rubber) a.flags |= kInvert;
    if (barrels_ & kBarrelLower) a.flags |= kBarrel;
    a.buttons = (barrels_ & kBarrelUpper) != 0;
    a.pressure = force_.value;
    if (a.pressure) a.flags |= tool_ == Tool::rubber ? kEraser : kTip;
    append(out, a.pressure ? (down_ ? Phase::drag : Phase::down) : (down_ ? Phase::up : Phase::hover));
    down_ = a.pressure != 0;
  }

  void finish(PenUpdate &out)
  {
    head_ = count_ = 0;
    haveForce_ = false;
    force_ = {};
    barrels_ = 0;
    ended_ = true;
    endTime_ = now_;
    if (!near()) return;
    if (down_) point(out);
    sample_.axes = {};
    append(out, Phase::depart);
    tool_ = Tool::unknown;
  }

  const PenBinding binding_;
  const uint32_t age_, rotation_;
  static constexpr unsigned kQueue = 10;
  struct Force { uint64_t time; int32_t value; };
  Force queue_[kQueue]{}, force_{};
  bool haveForce_ = false;
  unsigned head_ = 0, count_ = 0;
  History lastForce_, lastUsage_;
  FrameSequence transport_, planes_;
  PenSample sample_;
  Tool tool_ = Tool::unknown;
  uint64_t now_ = 0, pointTime_ = 0, endTime_ = 0;
  uint8_t barrels_ = 0;
  bool started_ = false, closed_ = false, down_ = false, ended_ = false, tiltValid_ = false;
};

}  // namespace pianotouch::stylus
#endif
