// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline Pen/Stylus HID, Focus Pen BLE reports 5/2, NT36532E type-29 frames,
// and touch handoff.
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. stylus_hid_host.cpp -o /tmp/stylus_hid_host && /tmp/stylus_hid_host
#include "PenFixture.h"
#include "../PianoAuto/TouchRotation.h"
#include <initializer_list>
#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <vector>

#if defined(__APPLE__) && __has_include(<IOKit/hid/IOHIDUsageTables.h>)
#include <IOKit/hid/IOHIDUsageTables.h>
#else
enum {
  kHIDPage_Button = 0x09, kHIDPage_Digitizer = 0x0d, kHIDPage_GenericDesktop = 0x01,
  kHIDUsage_Dig_Pen = 0x02, kHIDUsage_Dig_Stylus = 0x20, kHIDUsage_Dig_TipSwitch = 0x42,
  kHIDUsage_Dig_BarrelSwitch = 0x44, kHIDUsage_Dig_Eraser = 0x45, kHIDUsage_Dig_Invert = 0x3c,
  kHIDUsage_Dig_InRange = 0x32, kHIDUsage_Dig_TipPressure = 0x30, kHIDUsage_Dig_XTilt = 0x3d,
  kHIDUsage_Dig_YTilt = 0x3e, kHIDUsage_GD_X = 0x30, kHIDUsage_GD_Y = 0x31,
};
#endif

using namespace penfixture;
using namespace pianotouch;
using namespace pianotouch::stylus;

static unsigned checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static bool sameAxes(const PenAxes &a, const PenAxes &b)
{
  return a.flags == b.flags && a.buttons == b.buttons && a.pressure == b.pressure && a.tiltX == b.tiltX &&
         a.tiltY == b.tiltY;
}

static bool samePoint(PanelPoint a, PanelPoint b)
{
  return a.x == b.x && a.y == b.y;
}

static void testDescriptor()
{
  // Independent HID 1.11 fixture for the input layout: the reference contract's
  // field set (pressure 8191, tilt +-60, Button-page second barrel). Check
  // usage IDs against Apple's SDK on macOS and fixed HID Usage Tables values
  // elsewhere.
  constexpr uint8_t expected[] = {
    0x05, kHIDPage_Digitizer, 0x09, kHIDUsage_Dig_Pen, 0xa1, 1, 0x85, 1,
    0x09, kHIDUsage_Dig_Stylus, 0xa1, 2,
    0x09, kHIDUsage_Dig_TipSwitch, 0x09, kHIDUsage_Dig_BarrelSwitch,
    0x09, kHIDUsage_Dig_Eraser, 0x09, kHIDUsage_Dig_Invert, 0x09, kHIDUsage_Dig_InRange,
    0x15, 0, 0x25, 1, 0x65, 0, 0x75, 1, 0x95, 5, 0x81, 2,
    0x15, 0, 0x25, 1, 0x65, 0, 0x75, 1, 0x95, 3, 0x81, 3,
    0x05, kHIDPage_GenericDesktop, 0x09, kHIDUsage_GD_X,
    0x15, 0, 0x26, 0x7f, 0x0c, 0x65, 0, 0x75, 16, 0x95, 1, 0x81, 2,
    0x09, kHIDUsage_GD_Y,
    0x15, 0, 0x26, 0x57, 0x08, 0x65, 0, 0x75, 16, 0x95, 1, 0x81, 2,
    0x05, kHIDPage_Digitizer, 0x09, kHIDUsage_Dig_TipPressure,
    0x15, 0, 0x26, 0xff, 0x1f, 0x65, 0, 0x75, 16, 0x95, 1, 0x81, 2,
    0x09, kHIDUsage_Dig_XTilt, 0x09, kHIDUsage_Dig_YTilt,
    0x15, 0xc4, 0x25, 60, 0x65, 0x14, 0x75, 8, 0x95, 2, 0x81, 2,
    0x05, kHIDPage_Button, 0x09, 2,
    0x15, 0, 0x25, 2, 0x65, 0, 0x75, 1, 0x95, 2, 0x81, 2,
    0x15, 0, 0x25, 1, 0x65, 0, 0x75, 1, 0x95, 6, 0x81, 3,
    0xc0, 0xc0,
  };
  const auto d = makePenDescriptor();
  CHECK(d.length == sizeof expected);
  CHECK(std::equal(std::begin(expected), std::end(expected), d.bytes));
  CHECK(validatePenDescriptor(expected, sizeof expected));
  CHECK(!validatePenDescriptor(nullptr, sizeof expected));
  CHECK(!validatePenDescriptor(expected, std::numeric_limits<size_t>::max()));
  for (size_t len = 0; len < sizeof expected; ++len) {
    const std::vector<uint8_t> truncated(expected, expected + len);
    CHECK(!validatePenDescriptor(truncated.data(), truncated.size()));
  }
  std::vector<uint8_t> bytes(expected, std::end(expected));
  bytes.push_back(0xc0);
  CHECK(!validatePenDescriptor(bytes.data(), bytes.size()));
  bytes.pop_back();
  // Same schema with an extended Usage item and a two-byte Report Size.
  bytes.erase(bytes.begin() + 2, bytes.begin() + 4);
  bytes.insert(bytes.begin() + 2, {0x0b, 2, 0, 0x0d, 0});
  const auto size = std::find(bytes.begin(), bytes.end(), 0x75);
  *size = 0x76;
  bytes.insert(size + 2, 0);
  CHECK(validatePenDescriptor(bytes.data(), bytes.size()));
  // Corrupt page, collection types, ID, usage, count, flags, logical bounds or unit.
  constexpr size_t offsets[] = {1, 5, 7, 9, 11, 13, 31, 33, 54, 85, 100, 102, 114, 136, 140};
  static_assert(sizeof expected == 141);
  for (size_t i : offsets) {
    auto malformed = d;
    malformed.bytes[i] ^= 0x04;
    CHECK(!validatePenDescriptor(malformed.bytes, malformed.length));
  }
  // Large count/size values reach Input validation without driving its loop.
  for (const uint8_t item : {0x75, 0x95}) {
    bytes.assign(expected, std::end(expected));
    const auto first = std::find(bytes.begin(), bytes.end(), item);
    const auto insertAt = bytes.erase(first, first + 2);
    bytes.insert(insertAt, {uint8_t(item | 2), 0xff, 0xff, 0xff, 0xff});
    CHECK(!validatePenDescriptor(bytes.data(), bytes.size()));
  }
  for (const uint8_t item : {0xa1, 0xfe}) {
    bytes.assign(expected, std::end(expected));
    bytes.insert(bytes.begin() + 12, {item, 0xff, 0xff, 0xff, 0xff});
    CHECK(!validatePenDescriptor(bytes.data(), bytes.size()));
  }
}

using HidBytes = std::array<uint8_t, kPenReportBytes>;

static void testPenReports()
{
  const PenSample sample{{3199, 2135}, {0x1f, 1, 8191, -60, 60}};
  constexpr HidBytes expected{1, 0x1f, 0x7f, 0x0c, 0x57, 0x08, 0xff, 0x1f, 0xc4, 0x3c, 1};
  HidBytes packed{};
  CHECK(packPenReport(sample, 0, packed.data(), packed.size()));
  CHECK(packed == expected);
  PenSample decoded;
  CHECK(decodePenReport(expected.data(), expected.size(), decoded));
  CHECK(samePoint(decoded.point, sample.point) && sameAxes(decoded.axes, sample.axes));
  CHECK(!packPenReport(sample, 0, nullptr, sizeof packed));
  CHECK(!decodePenReport(nullptr, sizeof packed, decoded));
  constexpr uint8_t guard = 0xee;
  std::array<uint8_t, 13> buffer;
  buffer.fill(guard);
  for (size_t len = 0; len < expected.size(); ++len) {
    CHECK(!packPenReport(sample, 0, buffer.data() + 1, len));
    const std::vector<uint8_t> truncated(expected.data(), expected.data() + len);
    CHECK(!decodePenReport(truncated.data(), truncated.size(), decoded));
  }
  CHECK(std::all_of(buffer.begin(), buffer.end(), [](uint8_t b) { return b == guard; }));
  CHECK(packPenReport(sample, 0, buffer.data() + 1, buffer.size() - 1));
  CHECK(buffer.front() == guard && buffer.back() == guard);
  CHECK(decodePenReport(buffer.data() + 1, buffer.size() - 1, decoded));
  CHECK(samePoint(decoded.point, sample.point) && sameAxes(decoded.axes, sample.axes));
  // Reject bad ID, nonzero padding, out-of-range bounds and inconsistent switches.
  const HidBytes invalid[] = {
    {0, 0x1f, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 0x30, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 0x10, 0x80, 0x0c, 0, 0, 0, 0, 0, 0, 0},
    {1, 0x10, 0, 0, 0x58, 0x08, 0, 0, 0, 0, 0},
    {1, 0x11, 0, 0, 0, 0, 0, 0x20, 0, 0, 0},
    {1, 0x10, 0, 0, 0, 0, 1, 0, 0, 0, 0},
    {1, 0x10, 0, 0, 0, 0, 0, 0, 0x3d, 0, 0},
    {1, 0x10, 0, 0, 0, 0, 0, 0, 0, 0xc3, 0},
    {1, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 2},
    {1, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 0x00, 0, 0, 0, 0, 0, 0, 1, 0, 0},
  };
  for (const auto &bad : invalid) {
    CHECK(!decodePenReport(bad.data(), bad.size(), decoded));
    CHECK(samePoint(decoded.point, sample.point) && sameAxes(decoded.axes, sample.axes));
  }
  for (unsigned flags = 0; flags <= 255; ++flags) {
    const PenSample raw{{0, 0}, {uint8_t(flags), 0, 123, -1, 45}};
    CHECK(packPenReport(raw, 0, packed.data(), packed.size()));
    CHECK(decodePenReport(packed.data(), packed.size(), decoded));
    const unsigned activeFlags = flags & 16 ? flags & 31 : 0;
    CHECK(decoded.axes.flags == activeFlags);
    CHECK(decoded.axes.buttons == 0);
    CHECK(decoded.axes.pressure == (activeFlags & 5 ? 123 : 0));
    CHECK(decoded.axes.tiltX == (activeFlags ? -1 : 0) && decoded.axes.tiltY == (activeFlags ? 45 : 0));
  }
}

static void testRotation()
{
  constexpr int32_t low = std::numeric_limits<int32_t>::min(), high = std::numeric_limits<int32_t>::max();
  constexpr PanelPoint inputs[]{{low, low}, {high, low}, {high, high}, {low, high}, {800, 500}};
  constexpr PanelPoint expected[]{{0, 0}, {3199, 0}, {3199, 2135}, {0, 2135}, {800, 500}};
  constexpr int32_t tilt[][2]{{-33, 60}, {-60, -33}, {33, -60}, {60, 33}};
  for (unsigned r = 0; r < 4; ++r) {
    for (unsigned i = 0; i < 5; ++i) {
      HidBytes packet{};
      CHECK(packPenReport({inputs[i], {0x11, 0, high, -33, high}}, r * 90, packet.data(), packet.size()));
      PenSample out;
      CHECK(decodePenReport(packet.data(), packet.size(), out));
      CHECK(samePoint(out.point, expected[i]));
      CHECK(sameAxes(out.axes, {0x11, 0, 8191, tilt[r][0], tilt[r][1]}));
    }
  }
  const auto fallback = mapPen({inputs[4], {0x11, 0, low, low, high}}, 45);
  CHECK(samePoint(fallback.point, inputs[4]));
  CHECK(sameAxes(fallback.axes, {0x11, 0, 0, -60, 60}));
}

constexpr uint16_t kHandle = 0x3412, kUsageHandle = 0x7856;
constexpr HogpReport pressureReport{kHandle, kPressureReportId, kInputReport},
    buttonsReport{kUsageHandle, kButtonsReportId, kInputReport};
constexpr size_t kPressureBytes = kAttHeaderBytes + kPressureReportBytes;
constexpr size_t kButtonsBytes = kAttHeaderBytes + kButtonsReportBytes;

static std::vector<uint8_t> pressurePacket(int32_t force, uint8_t fill = 0)
{
  std::vector<uint8_t> bytes(kPressureBytes, fill);
  bytes[0] = kAttNotification;
  writeLe(bytes.data() + 1, kHandle, 2);
  bytes[3] = kPressureReportId;
  writeLe(bytes.data() + 4, uint32_t(force), 2);
  return bytes;
}

static std::vector<uint8_t> buttonsPacket(uint8_t usage)
{
  return {kAttNotification, uint8_t(kUsageHandle), uint8_t(kUsageHandle >> 8), kButtonsReportId, usage};
}

static void testBle()
{
  // The reference reader model: report 5 is the pressure (LE16, 0..8191; the
  // other 12 bytes are reserved), report 2 the barrel usage byte.
  int32_t pressure = -1;
  uint8_t barrels = 0xff;
  const auto down = pressurePacket(564, 0xa5);
  CHECK(decodePressureNotification(pressureReport, down.data(), down.size(), pressure));
  CHECK(pressure == 564);
  CHECK(decodePressureNotification(pressureReport, pressurePacket(0).data(), kPressureBytes, pressure) && pressure == 0);
  CHECK(decodePressureNotification(pressureReport, pressurePacket(kPressureMax).data(), kPressureBytes, pressure) &&
        pressure == kPressureMax);
  CHECK(!decodePressureNotification(pressureReport, pressurePacket(kPressureMax + 1).data(), kPressureBytes, pressure));
  CHECK(decodePressureNotification(pressureReport, pressurePacket(10, 0xee).data(), kPressureBytes, pressure) &&
        pressure == 10);   // the reserved bytes carry anything
  CHECK(!decodePressureNotification(pressureReport, nullptr, kPressureBytes, pressure));
  for (size_t len = 0; len < down.size(); ++len) {
    const std::vector<uint8_t> truncated(down.data(), down.data() + len);
    CHECK(!decodePressureNotification(pressureReport, truncated.data(), truncated.size(), pressure));
  }
  std::vector<uint8_t> extra(down);
  extra.push_back(0);
  CHECK(decodePressureNotification(pressureReport, extra.data(), extra.size(), pressure) && pressure == 564);
  auto extended = buttonsPacket(kBarrelUpperUsage);
  extended.push_back(0x6e);
  CHECK(decodeButtonsNotification(buttonsReport, extended.data(), extended.size(), barrels) && barrels == kBarrelUpper);
  const HogpReport wrongReports[] = {{0x1234, kPressureReportId, kInputReport}, {0, kPressureReportId, kInputReport},
                                     {kHandle, kInputReport, kInputReport}, {kHandle, kPressureReportId, 2}};
  for (const HogpReport &wrong : wrongReports)
    CHECK(!decodePressureNotification(wrong, down.data(), down.size(), pressure));
  const auto lower = buttonsPacket(kBarrelLowerUsage), upper = buttonsPacket(kBarrelUpperUsage),
             none = buttonsPacket(0);
  CHECK(decodeButtonsNotification(buttonsReport, lower.data(), kButtonsBytes, barrels) && barrels == kBarrelLower);
  CHECK(decodeButtonsNotification(buttonsReport, upper.data(), kButtonsBytes, barrels) && barrels == kBarrelUpper);
  CHECK(decodeButtonsNotification(buttonsReport, none.data(), kButtonsBytes, barrels) && barrels == 0);
  CHECK(!decodeButtonsNotification(buttonsReport, buttonsPacket(0x6e).data(), kButtonsBytes, barrels));   // P81c squeeze
  for (unsigned usage = 1; usage <= 255; ++usage) {
    if (usage == kBarrelLowerUsage || usage == kBarrelUpperUsage) continue;
    const auto packet = buttonsPacket(uint8_t(usage));
    CHECK(!decodeButtonsNotification(buttonsReport, packet.data(), packet.size(), barrels));
  }
  CHECK(barrels == 0);
  for (size_t len = 0; len < kButtonsBytes; ++len) {
    CHECK(!decodeButtonsNotification(buttonsReport, lower.data(), len, barrels));
    CHECK(!decodePressureNotification(pressureReport, lower.data(), len, pressure));
  }
  for (const HogpReport &wrong : wrongReports)
    CHECK(!decodeButtonsNotification(wrong, lower.data(), lower.size(), barrels));
  CHECK(!decodeButtonsNotification(buttonsReport, nullptr, kButtonsBytes, barrels));
  CHECK(!decodeButtonsNotification(buttonsReport, down.data(), down.size(), barrels));   // report 5 is not report 2
}

// --- NT36532E type-29 packets --------------------------------------------------------------

// Synthetic solver answers only. The model must never extract these from
// raw distance, diagnostic pressure, a hand quarter or reserved BLE bytes.
constexpr PenBinding owner{42, pressureReport, buttonsReport};

static PenUpdate panel(PenFusion &m, uint64_t t, uint16_t number, Tool tool = Tool::nib,
                       PanelPoint xy = {10, 12}, int tx = 0, int ty = 0)
{
  const auto f = stylusFrame(number);
  const PenSolution solution{number, xy, tx, ty, tool, true, true};
  return m.panelFrame(t, {owner.epoch, t}, f.data(), f.size(), &solution);
}

static PenUpdate force(PenFusion &m, uint64_t t, int v)
{
  const auto bytes = pressurePacket(v, 0xff);
  return m.pressure(t, {owner.epoch, t}, bytes.data(), bytes.size());
}

static PenUpdate usage(PenFusion &m, uint64_t t, uint8_t v)
{
  const auto bytes = buttonsPacket(v);
  return m.buttons(t, {owner.epoch, t}, bytes.data(), bytes.size());
}

static void phases(const PenUpdate &u, std::initializer_list<Phase> expected)
{
  CHECK(u.count == expected.size());
  unsigned i = 0;
  for (Phase phase : expected) {
    CHECK(i < u.count && u.changes[i].phase == phase);
    ++i;
  }
}

static PenSample sample(const PenUpdate &u, unsigned i = 0)
{
  PenSample result{};
  CHECK(i < u.count && decodePenReport(u.changes[i].report, kPenReportBytes, result));
  return result;
}

static void testSeparateReports()
{
  PenBinding split = owner;
  split.force.framing = split.usage.framing = ReportId::separate;
  PenFusion pen(split, 100);
  auto pressure = pressurePacket(0x105, 0xee);   // low byte aliases the report ID
  auto buttons = buttonsPacket(kBarrelUpperUsage);
  pressure.erase(pressure.begin() + kAttHeaderBytes);
  buttons.erase(buttons.begin() + kAttHeaderBytes);
  for (size_t n = 0; n < pressure.size(); ++n) {
    int32_t value = -1;
    CHECK(!decodePressureNotification(split.force, pressure.data(), n, value) && value == -1);
  }
  phases(pen.buttons(1, {42, 1}, buttons.data(), buttons.size()), {});
  auto hover = panel(pen, 2, 1);
  phases(hover, {Phase::arrive, Phase::hover});
  CHECK(!hover.changes[1].pressureValid && sample(hover, 1).axes.buttons);
  pressure.push_back(0xee);  // optional trailing data makes this as long as an ID-inclusive report
  phases(pen.pressure(3, {42, 3}, pressure.data(), pressure.size()), {});
  const auto down = panel(pen, 4, 2);
  phases(down, {Phase::down});
  CHECK(down.changes[0].pressureValid && sample(down).axes.pressure == 0x105);
  buttons.back() = 0;
  auto clear = pen.buttons(5, {42, 5}, buttons.data(), buttons.size());
  phases(clear, {Phase::drag});
  CHECK(!sample(clear).axes.buttons && sample(clear).axes.pressure == 0x105);
  pressure[kAttHeaderBytes] = pressure[kAttHeaderBytes + 1] = 0;
  phases(pen.pressure(6, {42, 6}, pressure.data(), pressure.size()), {});
  auto up = panel(pen, 7, 3);
  phases(up, {Phase::up});
  CHECK(up.changes[0].pressureValid && !sample(up).axes.pressure);
  auto after = panel(pen, 106, 4);
  phases(after, {Phase::hover});
  CHECK(!after.changes[0].pressureValid);
  phases(pen.disconnect(), {Phase::depart});
}

static void testLostOutput()
{
  PenFusion m(owner, 20);
  phases(force(m, 1, 564), {});
  const auto first = panel(m, 2, 7);
  phases(first, {Phase::arrive, Phase::down});
  CHECK(sameAxes(sample(first, 1).axes, {kInRange | kTip, 0, 564, 0, 0}));
  phases(panel(m, 3, 7), {});
  // Teardown cannot be rejected by timestamp order.
  const auto end = m.disconnect();
  phases(end, {Phase::up, Phase::depart});
  CHECK(!end.changes[0].pressureValid && !end.changes[1].pressureValid);
  CHECK(samePoint(sample(end).point, {10, 12}) && sameAxes(sample(end).axes, {kInRange}));
  CHECK(sameAxes(sample(end, 1).axes, {}));
  phases(m.disconnect(), {});
  phases(force(m, 4, 322), {});
  phases(panel(m, 5, 8), {});

  PenFusion fresh(owner, 20);
  auto f = stylusFrame();
  std::fill_n(f.data() + 1, 6, 0xfd);
  PenSolution answer{7, {10, 12}, 0, 0, Tool::nib, true, true};
  phases(fresh.panelFrame(4, {42, 4}, f.data(), f.size(), &answer), {});
  phases(panel(fresh, 5, 7), {Phase::arrive, Phase::hover});
  phases(fresh.panelFrame(6, {42, 6}, f.data(), f.size(), &answer), {Phase::depart});
}

static void testOrigin()
{
  PenFusion m(owner, 20);
  auto f = stylusFrame(10);
  PenSolution answer{10, {0, 0}, -20, 22, Tool::nib, true, true};
  phases(m.panelFrame(1, {41, 1}, f.data(), f.size(), &answer), {});
  phases(m.panelFrame(2, {42, 2}, nullptr, f.size(), &answer), {});
  phases(m.panelFrame(3, {42, 3}, f.data(), f.size() - 1, &answer), {});
  phases(m.panelFrame(4, {42, 4}, f.data(), f.size(), nullptr), {});
  answer.frameNo = 10;
  f = stylusFrame(11);
  phases(m.panelFrame(5, {42, 5}, f.data(), f.size(), &answer), {});
  phases(panel(m, 6, 12, Tool::unknown), {});
  phases(panel(m, 7, 13, Tool::nib, {-1, 0}), {});
  phases(panel(m, 8, 14, Tool::nib, {3199, 2136}), {});
  PenFusion limits(owner, 20);
  const auto clipped = panel(limits, 9, 15, Tool::nib, {10, 12}, 61);
  phases(clipped, {Phase::arrive, Phase::hover});
  CHECK(sample(clipped, 1).axes.tiltX == 60);
  phases(limits.poll(29), {Phase::depart});

  auto bytes = pressurePacket(700);
  phases(m.pressure(10, {41, 10}, bytes.data(), bytes.size()), {});
  phases(m.pressure(11, {42, 12}, bytes.data(), bytes.size()), {});
  phases(m.pressure(12, {42, 12}, bytes.data(), bytes.size() - 1), {});
  bytes[1] ^= 1;
  phases(m.pressure(13, {42, 13}, bytes.data(), bytes.size()), {});
  bytes[1] ^= 1;
  phases(m.pressure(30, {42, 10}, bytes.data(), bytes.size()), {});
  const auto start = panel(m, 31, 16);
  phases(start, {Phase::arrive, Phase::hover});
  CHECK(sameAxes(sample(start, 1).axes, {kInRange}));
  phases(m.pressure(32, {42, 30}, bytes.data(), bytes.size()), {});
  phases(m.pressure(33, {42, 30}, bytes.data(), bytes.size()), {});
  bytes[4] = 0;
  phases(m.pressure(34, {42, 29}, bytes.data(), bytes.size()), {});
  phases(panel(m, 35, 15), {});
  auto down = panel(m, 36, 17);
  phases(down, {Phase::down});
  CHECK(sample(down).axes.pressure == 700);
  phases(force(m, 37, 0), {});
  phases(panel(m, 38, 18), {Phase::up});
  phases(force(m, 39, 8191), {});
  phases(panel(m, 40, 19), {Phase::down});
  f = stylusFrame(20);
  answer.frameNo = 20;
  answer.inRange = false;
  phases(m.panelFrame(41, {42, 41}, f.data(), f.size(), &answer), {Phase::up, Phase::depart});
  phases(panel(m, 42, 21), {Phase::arrive, Phase::hover});
}

static void testExpiry()
{
  PenFusion m(owner, 20);
  phases(usage(m, 6, kBarrelUpperUsage), {});
  phases(force(m, 7, 564), {});
  auto start = panel(m, 8, 1);
  phases(start, {Phase::arrive, Phase::down});
  CHECK(sameAxes(sample(start, 1).axes, {kTip | kInRange, 1, 564}));
  phases(panel(m, 25, 2), {Phase::drag});
  auto clear = m.poll(26);
  phases(clear, {Phase::drag});
  CHECK(sameAxes(sample(clear).axes, {kTip | kInRange, 0, 564}));
  phases(m.poll(27), {Phase::up});
  phases(usage(m, 28, kBarrelLowerUsage), {Phase::hover});
  phases(force(m, 29, 800), {});
  phases(panel(m, 30, 3), {Phase::down});
  phases(force(m, 48, 999), {Phase::drag});  // button timed out
  const auto restart = panel(m, 50, 4);
  phases(restart, {Phase::up, Phase::depart, Phase::arrive, Phase::hover});
  CHECK(!sample(restart, 3).axes.pressure);
  phases(m.poll(70), {Phase::depart});
  phases(m.poll(71), {});

  PenFusion edge(owner, 10);
  constexpr uint64_t last = std::numeric_limits<uint64_t>::max();
  phases(force(edge, last - 4, 123), {});
  phases(panel(edge, last - 2, 65535), {Phase::arrive, Phase::down});
  phases(panel(edge, 0, 0), {Phase::drag});
  phases(panel(edge, 1, 65535), {});
  phases(edge.poll(last), {});
  phases(edge.poll(4), {});
  phases(edge.poll(5), {Phase::up});
  phases(edge.poll(10), {Phase::depart});
  phases(edge.disconnect(), {});

  // A delayed matrix cannot consume a later force. Expiring a barrel
  // during a tool switch exercises the largest possible output batch.
  PenFusion delayed(owner, 20);
  phases(usage(delayed, 1, kBarrelLowerUsage), {});
  phases(force(delayed, 3, 111), {});
  auto f = stylusFrame(1);
  const PenSolution answer{1, {0, 0}, 0, 0, Tool::nib, true, true};
  phases(delayed.panelFrame(4, {42, 2}, f.data(), f.size(), &answer), {Phase::arrive, Phase::hover});
  phases(panel(delayed, 5, 2), {Phase::down});
  phases(panel(delayed, 21, 3, Tool::rubber), {Phase::up, Phase::depart, Phase::arrive, Phase::hover});
  const auto late = pressurePacket(99);
  phases(delayed.pressure(22, {42, 20}, late.data(), late.size()), {});
  phases(panel(delayed, 23, 4, Tool::rubber), {Phase::hover});
  phases(delayed.poll(43), {Phase::depart});

  PenFusion queue(owner, 100);
  for (int i = 1; i <= 11; ++i) phases(force(queue, i, i), {});
  CHECK(sample(panel(queue, 12, 1), 1).axes.pressure == 2);
  phases(panel(queue, 13, 1), {});
  phases(force(queue, 14, 8192), {});
  CHECK(sample(panel(queue, 15, 2)).axes.pressure == 3);
  CHECK(sample(panel(queue, 16, 3)).axes.pressure == 4);
}

static void testPortraitSolution()
{
  constexpr int32_t low = std::numeric_limits<int32_t>::min(), high = std::numeric_limits<int32_t>::max();
  const PortraitTilt extreme{low, high};
  const auto edge = m80pSolution(1, true, 0, 319999, &extreme);
  CHECK(edge.inRange && edge.tiltValid && edge.tiltX == 60 && edge.tiltY == 60);
  CHECK(samePoint(edge.point, {3199, 2135}));
  CHECK(samePoint(m80pSolution(1, true, 213599, 0, nullptr).point, {0, 0}));
  CHECK(!m80pSolution(1, true, low, high, &extreme).inRange);
  CHECK(!m80pSolution(1, true, 213600, 0, nullptr).inRange);
  CHECK(!m80pSolution(1, true, 0, 320000, nullptr).inRange);

  // Fixed asymmetric point and opposing tilt distinguish swap, sign,
  // scale, double inversion and a second display rotation.
  const PortraitTilt tilt{23, -37}, upright{};
  const PanelPoint desktop[]{{400, 1800}, {335, 400}, {2799, 335}, {1800, 2799}};
  const int turned[][2]{{-37, -23}, {23, -37}, {37, 23}, {-23, 37}};
  for (unsigned i = 0; i < 4; ++i) {
    PenFusion m(owner, 100, i * 90);
    auto solved = [&](uint16_t counter, uint16_t matrix, bool valid, const PortraitTilt *ring) {
      auto f = stylusFrame(matrix);
      writeLe(f.data() + kTransportBytes + 2, counter, 2);
      const auto solution = m80pSolution(matrix, valid, 33599, 40099, ring);
      return m.panelFrame(counter, {owner.epoch, counter}, f.data(), f.size(), &solution);
    };
    phases(force(m, 1, 564), {});
    const auto first = solved(2, 100, true, &tilt);
    phases(first, {Phase::arrive, Phase::down});
    const auto point = sample(first, 1);
    CHECK(samePoint(point.point, {400, 1800}));
    CHECK(first.changes[1].tiltValid && point.axes.tiltX == turned[i][0] && point.axes.tiltY == turned[i][1]);
    const auto xy = pat_rotate(i * 90, point.point.x, point.point.y, kPanelW, kPanelH);
    CHECK(xy.x == desktop[i].x && xy.y == desktop[i].y);
    phases(solved(3, 100, true, nullptr), {});  // same planes in a new transport packet
    const auto missing = solved(4, 1, true, nullptr);
    phases(missing, {Phase::drag});
    CHECK(!missing.changes[0].tiltValid && sameAxes(sample(missing).axes, {kInRange | kTip, 0, 564}));
    const auto zero = solved(5, 2, true, &upright);
    phases(zero, {Phase::drag});
    CHECK(zero.changes[0].tiltValid && sameAxes(sample(zero).axes, sample(missing).axes));
    const auto lost = solved(6, 3, false, &tilt);
    phases(lost, {Phase::up, Phase::depart});
    CHECK(!lost.changes[1].tiltValid && !sample(lost).axes.pressure);
    phases(solved(7, 4, true, nullptr), {Phase::arrive, Phase::hover});
    const auto f = stylusFrame(8);
    phases(m.panelFrame(8, {owner.epoch, 8}, f.data(), f.size(), nullptr), {Phase::depart});
  }
}

// tooling/native/piano-pen/pen1.svg. Only the targets are prescribed.
// Coordinates, force and tilt below are synthetic reference inputs.
static void testAnnotatedStroke()
{
  constexpr PanelPoint grid[]{{96, 96}, {1600, 96}, {3103, 96}, {96, 1068}, {1600, 1068}, {3103, 1068},
                              {96, 2039}, {1600, 2039}, {3103, 2039}, {864, 624}, {2312, 824}};
  constexpr PanelPoint portrait[]{{203999, 9600}, {203999, 160000}, {203999, 310300},
                                  {106799, 9600}, {106799, 160000}, {106799, 310300},
                                  {9699, 9600}, {9699, 160000}, {9699, 310300}, {151199, 86400}, {131199, 231200}};
  for (unsigned i = 0; i < std::size(grid); ++i) {
    const auto target = m80pSolution(i, true, portrait[i].x, portrait[i].y, nullptr);
    CHECK(target.inRange && !target.tiltValid && samePoint(target.point, grid[i]));
  }
  constexpr struct {
    int x, pressure;
    PortraitTilt ring;
    int tx, ty;
    Phase phase;
  } stroke[] = {
    {160, 0, {0, 0}, 0, 0, Phase::hover},
    {640, 564, {0, 30}, 30, 0, Phase::down},
    {1120, 3100, {0, -30}, -30, 0, Phase::drag},
    {1600, 6900, {0, 0}, 0, 0, Phase::drag},
    {2080, 3100, {-30, 0}, 0, 30, Phase::drag},
    {2560, 564, {30, 0}, 0, -30, Phase::drag},
    {3040, 0, {0, 0}, 0, 0, Phase::up},
  };
  PenFusion m(owner, 100);
  uint16_t n = 0;
  for (const auto &step : stroke) {
    const uint64_t t = 16 * ++n;
    phases(force(m, t, step.pressure), {});
    const auto f = stylusFrame(n, (n - 1) % 4 + 1);
    const auto answer = m80pSolution(n, true, 62399, step.x * 100, &step.ring);
    const auto change = m.panelFrame(t + 1, {owner.epoch, t + 1}, f.data(), f.size(), &answer);
    if (n == 1) phases(change, {Phase::arrive, Phase::hover});
    else phases(change, {step.phase});
    const unsigned index = n == 1 ? 1 : 0;
    const auto point = sample(change, index);
    CHECK(change.changes[index].pressureValid && change.changes[index].tiltValid);
    CHECK(samePoint(point.point, {step.x, 1512}));
    CHECK(point.axes.pressure == step.pressure && point.axes.tiltX == step.tx && point.axes.tiltY == step.ty);
    CHECK(point.axes.flags == (step.pressure ? kTip | kInRange : kInRange));
  }
  phases(m.disconnect(), {Phase::depart});
}

static void testContinuousForce()
{
  // A replacement arrived before the old sample expired. At the frame
  // boundary the tip must stay down, even at the exact age limit.
  PenFusion m(owner, 20);
  phases(force(m, 1, 111), {});
  phases(panel(m, 2, 1), {Phase::arrive, Phase::down});
  phases(panel(m, 12, 2), {Phase::drag});
  phases(force(m, 20, 222), {});
  auto continued = panel(m, 21, 3);
  phases(continued, {Phase::drag});
  CHECK(sample(continued).axes.pressure == 222);
  phases(force(m, 39, 0), {});
  phases(panel(m, 40, 4), {Phase::up});
  phases(m.disconnect(), {Phase::depart});
}

static void testTools()
{
  PenFusion m(owner, 100, 90);
  phases(panel(m, 1, 1), {Phase::arrive, Phase::hover});
  Tool current = Tool::nib;
  for (unsigned i = 0; i < 20; ++i) {
    const uint64_t t = 2 + 6 * i;
    const uint16_t n = uint16_t(2 + 2 * i);
    const Tool next = current == Tool::nib ? Tool::rubber : Tool::nib;
    phases(force(m, t, 345), {});
    const auto down = panel(m, t + 1, n, current, {400, 1800}, -25, 47);
    phases(down, {Phase::down});
    const auto contact = sample(down);
    CHECK(samePoint(contact.point, {400, 1800}));
    CHECK(contact.axes.tiltX == -47 && contact.axes.tiltY == -25 && contact.axes.pressure == 345);
    CHECK(contact.axes.flags == (kInRange | (current == Tool::nib ? kTip : kEraser | kInvert)));
    const auto lower = usage(m, t + 2, kBarrelLowerUsage);
    phases(lower, {Phase::drag});
    CHECK((sample(lower).axes.flags & kBarrel) && !sample(lower).axes.buttons);
    const auto upper = usage(m, t + 3, kBarrelUpperUsage);
    phases(upper, {Phase::drag});
    CHECK(!(sample(upper).axes.flags & kBarrel) && sample(upper).axes.buttons);
    phases(usage(m, t + 3, kBarrelUpperUsage), {});
    phases(force(m, t + 4, 777), {});
    const auto change = panel(m, t + 5, n + 1, next, {900, 800}, 25, -47);
    phases(change, {Phase::up, Phase::depart, Phase::arrive, Phase::hover});
    CHECK(change.changes[0].tool == current && change.changes[1].tool == current);
    CHECK(change.changes[2].tool == next && change.changes[3].tool == next);
    CHECK(!sample(change).axes.pressure && !sample(change).axes.buttons && samePoint(sample(change).point, {400, 1800}));
    CHECK(sameAxes(sample(change, 1).axes, {}));
    const auto hover = sample(change, 3);
    CHECK(!hover.axes.pressure && !hover.axes.buttons && hover.axes.tiltX == 47 && hover.axes.tiltY == 25);
    current = next;
  }
  phases(m.disconnect(), {Phase::depart});
}

static void testStylusFrame()
{
  StylusFrameInfo info;
  const PacketBytes good = stylusPacket(2, 770, 1234, 1, 4, 4, 0x21);
  CHECK(parseStylusFrame(good.data(), good.size(), info));
  CHECK(info.valid());
  CHECK(info.quarter == 2 && info.frameNo == 770 && info.rawPressure == 1234);
  CHECK(info.scanMode == 4 && info.rateMode == 4 && kStylusRateHz[4] == 60 && info.rawDistance == 1);
  CHECK(info.frequencyRequest == 0x21);   // bounded: <= 63 with low nibble <= 3
  CHECK(!parseStylusFrame(good.data(), good.size() - 1, info) && info.reject == StylusReject::length);
  std::vector<uint8_t> shortPacket(good.begin(), good.end() - 1);
  CHECK(!parseStylusFrame(shortPacket.data(), shortPacket.size(), info) && info.reject == StylusReject::length);
  CHECK(!parseStylusFrame(nullptr, payloadBytes, info) && info.reject == StylusReject::length);
  {
    auto bad = good;
    bad[56] = 17;   // type 17 is explicitly not converted
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::type);
    bad[56] = 28;
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::type);
  }
  for (const unsigned offset : {48u, 49u, 71u, 72u, 73u, 74u}) {
    auto bad = good;
    bad[offset] = uint8_t(bad[offset] ^ 4);
    putChecksum(bad.data(), 0, payloadBytes);
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::geometry);
  }
  for (const uint8_t quarter : {0u, 5u, 200u}) {
    auto bad = stylusPacket(quarter);
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::quarter);
  }
  {
    auto bad = stylusPacket();
    writeLe(bad.data() + 76, kStylusQuarterBytes - 1, 2);   // a short quarter cannot fill the hand matrix
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::quarter);
  }
  for (const size_t offset : {4u, 12u, 16u, 200u, 3000u, 4500u}) {   // corrupt inside the outer region
    auto bad = good;
    bad[offset] ^= 0x80;
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::outerChecksum);
  }
  {
    auto bad = good;
    bad[0] ^= 0x80;   // the framing byte sits outside both checksums
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::marker);
  }
  {
    auto bad = good;
    bad[3000] ^= 0x40;   // the outer accepts the new sum, the stale trailer does not
    putChecksum(bad.data(), 0, payloadBytes);
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::trailerChecksum);
    bad = good;
    writeLe(bad.data() + kStylusTrailerOffset + 8, (kStylusTrailerOffset - 20) / 4 + 1, 4);   // one word over
    putChecksum(bad.data(), 0, payloadBytes);
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::trailerChecksum);
    bad = good;
    writeLe(bad.data() + kStylusTrailerOffset + 8, (kStylusTrailerOffset - 20) / 4 - 1, 4);   // one word short
    putChecksum(bad.data(), 0, payloadBytes);
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::trailerChecksum);
  }
}

static void testReportOwnership()
{
  // The reference and packet agree with each other, but identify the wrong field.
  auto force = pressurePacket(564);
  writeLe(force.data() + 1, kUsageHandle, 2);
  force[3] = kButtonsReportId;
  int32_t value = -1;
  CHECK(!decodePressureNotification(buttonsReport, force.data(), force.size(), value) && value == -1);
  auto button = buttonsPacket(kBarrelUpperUsage);
  writeLe(button.data() + 1, kHandle, 2);
  button[3] = kPressureReportId;
  uint8_t bits = 0xff;
  CHECK(!decodeButtonsNotification(pressureReport, button.data(), button.size(), bits) && bits == 0xff);
}

int main()
{
  testDescriptor();
  testPenReports();
  testRotation();
  testBle();
  testReportOwnership();
  testSeparateReports();
  testStylusFrame();
  testLostOutput();
  testOrigin();
  testPortraitSolution();
  testAnnotatedStroke();
  testContinuousForce();
  testTools();
  testExpiry();
  std::printf("stylus_hid_host: %u passed, %u failed\n", checks - failures, failures);
  return failures ? 1 : 0;
}
