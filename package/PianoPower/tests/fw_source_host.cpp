// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of the USB host source-lease permit from the firmware-sourced VBUS (FirmwareSource.h) and the charger notification
// fields the log prints (PianoMca.h piano_mca_notify_fields). The admitted sample is the live one of 12-06 18:49:52-18:50:20 on
// pad2 (the kernel log of that boot: "usb: a device is attached (we source) on CC2 ... typec 00 00
// 08 a6 b9 cb", "mca: bus 5080 mV 137 mA", "plug-in (0x21020) 1, Type-C mode (0x21015) 5 ... sink/source (0x21022) 2",
// "buck-safety: ... lpd=0", board temperatures connector 28 / connector 2 28 C), whose OTG boost/gate (0x200d/0x200e) read 0.
//   c++ -std=c++20 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../include fw_source_host.cpp -o /tmp/fw_source_host && /tmp/fw_source_host
#include "FirmwareSource.h"
#include "ChargerPmic.h"
#include "PianoMca.h"
#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace pianopower;

static int gFail = 0, gPass = 0;
#define CHECK(c, ...) do { if (c) ++gPass; else { ++gFail; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

static PortState port(uint8_t snk, uint8_t src, uint8_t misc)
{
  PortState p;
  p.ok = true;
  p.typec[0] = snk;
  p.typec[2] = src;
  p.typec[5] = misc;
  decodeTypec(p);
  return p;
}

static FwReading at(int32_t value, uint32_t ageMs = 300) { FwReading r; r.has = true; r.ageMs = ageMs; r.value = value; return r; }

// 12-06 18:49:54-18:50:20, pad2, a bus-powered hub with keyboard, mouse and headset, reverse orientation.
static FwSourceSample live()
{
  FwSourceSample s;
  s.wanted = true;
  const PortState p = port(0x00, 0x08, 0xcb);   // typec 00 00 08 a6 b9 cb
  s.portOk = p.ok; s.attached = p.attached; s.sinkSeen = p.sinkSeen; s.sourceSeen = p.sourceSeen; s.typecMisc = p.typec[5];
  s.contract = s.ownBus = s.boardAcked = s.settled = s.gaugesFresh = true;   // "settled 1", own-bus guard, board 0x7
  s.plugin = at(1);
  s.snkSrc = at(2);
  s.typecMode = at(5);
  s.busUv = at(5080000);
  s.ibusUa = at(137000);
  s.lpd = at(0);
  s.connValid = 3;
  s.connMilliC[0] = s.connMilliC[1] = 28000;
  return s;
}

static void testDecodeLive()
{
  const PortState hub = port(0x00, 0x08, 0xcb);
  CHECK(hub.attached && hub.cc == 2 && hub.sinkSeen && !hub.sourceSeen, "pad2 12-06 hub: attached on CC2, Rd seen, no Rp");
  const PortState cable = port(0x00, 0x04, 0xcb);   // pad1 12-06 17:33 / 11-30: Rd + Ra (a powered adapter cable)
  CHECK(cable.attached && cable.sinkSeen && !cable.sourceSeen, "pad1 powered cable: Rd + Ra seen as a sink partner");
  const PortState mac = port(0x02, 0x00, 0x29);     // 18:33:49 the Mac: "a source is attached (charger present) on CC1, Rp 3000"
  CHECK(mac.attached && mac.sourceSeen && !mac.sinkSeen && mac.cc == 1, "the Mac debug cable: a source (Rp), never a sink");
}

static void testLiveGranted()
{
  FirmwareSource fw;
  FwSourceSample s = live();
  CHECK(fw.step(s) == FwSourceWhy::ok && fw.granted(), "the 18:49 live sample grants the permit (boost/gate 0 not needed)");
  // pad1's powered adapter cable: Type-C mode 0, VBUS 5092 mV, 75 mA (klog-1624-1745.txt:8721-8728)
  FirmwareSource fw1;
  FwSourceSample p1 = live();
  const PortState cable = port(0x00, 0x04, 0xcb);
  p1.sinkSeen = cable.sinkSeen;
  p1.typecMode = at(0);
  p1.busUv = at(5092000);
  p1.ibusUa = at(75000);
  CHECK(fw1.step(p1) == FwSourceWhy::ok, "pad1's Rd + Ra session (Type-C mode 0) grants too");
  // the window edges
  FirmwareSource e;
  FwSourceSample x = live();
  x.busUv = at(4750000);
  x.ibusUa = at(1500000);
  CHECK(e.step(x) == FwSourceWhy::ok, "4.75 V and 1500 mA are inside the window");
  x.busUv = at(5500000);
  x.ibusUa = at(-1500000);
  CHECK(e.step(x) == FwSourceWhy::ok, "5.5 V inside; a negative-signed 1500 mA counts by its magnitude");
}

static void testDenied()
{
  struct Case { const char *name; void (*edit)(FwSourceSample &); FwSourceWhy want; };
  static const Case cases[] = {
    {"no ticket", [](FwSourceSample &s) { s.wanted = false; }, FwSourceWhy::noRequest},
    {"PMIC unread", [](FwSourceSample &s) { s.portOk = false; }, FwSourceWhy::pmicUnread},
    {"nothing attached", [](FwSourceSample &s) { s.attached = false; }, FwSourceWhy::detached},
    {"a charger / the Mac (Rp)", [](FwSourceSample &s) {
       const PortState mac = port(0x02, 0x00, 0x29);
       s.attached = mac.attached; s.sourceSeen = mac.sourceSeen; s.sinkSeen = mac.sinkSeen; s.typecMisc = 0x29;
       s.snkSrc = at(1); s.typecMode = at(3); s.busUv = at(4988000); s.ibusUa = at(494000); }, FwSourceWhy::partnerSource},
    {"a host / dock that sources (UCSI sink)", [](FwSourceSample &s) { s.contract = false; }, FwSourceWhy::contract},
    {"no Rd", [](FwSourceSample &s) { s.sinkSeen = false; }, FwSourceWhy::noRd},
    {"PMIC VBUS error", [](FwSourceSample &s) { s.typecMisc = 0xdb; }, FwSourceWhy::vbusError},
    {"own-bus guard off", [](FwSourceSample &s) { s.ownBus = false; }, FwSourceWhy::ownBus},
    {"board not ACKed", [](FwSourceSample &s) { s.boardAcked = false; }, FwSourceWhy::board},
    {"charging not settled", [](FwSourceSample &s) { s.settled = false; }, FwSourceWhy::unsettled},
    {"pump forward", [](FwSourceSample &s) { s.forward = true; }, FwSourceWhy::forward},
    {"gauges stale (fault)", [](FwSourceSample &s) { s.gaugesFresh = false; }, FwSourceWhy::gauges},
    {"gauge alert (fault)", [](FwSourceSample &s) { s.alert = true; }, FwSourceWhy::alert},
    {"lost notification (fault)", [](FwSourceSample &s) { s.lostNotification = true; }, FwSourceWhy::lostNotification},
    {"plug-in 0", [](FwSourceSample &s) { s.plugin = at(0); }, FwSourceWhy::plugin},
    {"plug-in never read", [](FwSourceSample &s) { s.plugin = FwReading{}; }, FwSourceWhy::plugin},
    {"sink/source 1 (we sink)", [](FwSourceSample &s) { s.snkSrc = at(1); }, FwSourceWhy::snkSrc},
    {"Type-C mode 3 (a charger's)", [](FwSourceSample &s) { s.typecMode = at(3); }, FwSourceWhy::typecMode},
    {"VBUS 4.6 V", [](FwSourceSample &s) { s.busUv = at(4601000); }, FwSourceWhy::vbusLow},
    {"VBUS collapsed", [](FwSourceSample &s) { s.busUv = at(6000); }, FwSourceWhy::vbusLow},
    {"VBUS 9 V", [](FwSourceSample &s) { s.busUv = at(9000000); }, FwSourceWhy::vbusHigh},
    {"VBUS 5.6 V", [](FwSourceSample &s) { s.busUv = at(5600000); }, FwSourceWhy::vbusHigh},
    {"IBUS 1501 mA", [](FwSourceSample &s) { s.ibusUa = at(1501000); }, FwSourceWhy::overCurrent},
    {"IBUS -2000 mA", [](FwSourceSample &s) { s.ibusUa = at(-2000000); }, FwSourceWhy::overCurrent},
    {"wet (LPD)", [](FwSourceSample &s) { s.lpd = at(1); }, FwSourceWhy::wet},
    {"wet (notification 4)", [](FwSourceSample &s) { s.wetNotified = true; }, FwSourceWhy::wet},
    {"LPD never read", [](FwSourceSample &s) { s.lpd = FwReading{}; }, FwSourceWhy::wet},
    {"no connector temperature", [](FwSourceSample &s) { s.connValid = 0; }, FwSourceWhy::noTemperature},
    {"connector 60 C", [](FwSourceSample &s) { s.connMilliC[1] = 60000; }, FwSourceWhy::hot},
  };
  for (const Case &c : cases) {
    FirmwareSource fw;
    FwSourceSample s = live();
    c.edit(s);
    const FwSourceWhy why = fw.step(s);
    CHECK(why == c.want && !fw.granted(), "denied: %s (got %s)", c.name, fwSourceWhyName(why));
  }
  // admission needs 2.5 s fresh readings
  for (FwReading FwSourceSample::*f : {&FwSourceSample::plugin, &FwSourceSample::snkSrc, &FwSourceSample::typecMode,
                                       &FwSourceSample::busUv, &FwSourceSample::ibusUa, &FwSourceSample::lpd}) {
    FirmwareSource fw;
    FwSourceSample s = live();
    (s.*f).ageMs = kFwSourceAdmitMs + 1;
    CHECK(fw.step(s) != FwSourceWhy::ok, "admission refuses a reading 2.501 s old");
    (s.*f).ageMs = kFwSourceAdmitMs;
    CHECK(fw.step(s) == FwSourceWhy::ok, "admission takes a reading 2.5 s old");
  }
  // the PMIC's misc bit 7 is not a moisture witness: set in every source sample on both pads (0xc9, 0xcb) while LPD reads dry
  FirmwareSource fw;
  FwSourceSample s = live();
  s.typecMisc = 0xc9;
  CHECK(fw.step(s) == FwSourceWhy::ok, "misc bit 7 alone (no VBUS error) does not refuse");
}

static void testHoldAndDrop()
{
  // granted, then each measured loss drops it at the next pass
  struct Drop { const char *name; void (*edit)(FwSourceSample &); };
  static const Drop drops[] = {
    {"detach", [](FwSourceSample &s) { s.attached = false; s.sinkSeen = false; }},
    {"moisture notification", [](FwSourceSample &s) { s.wetNotified = true; }},
    {"LPD wet", [](FwSourceSample &s) { s.lpd = at(1); }},
    {"VBUS sag", [](FwSourceSample &s) { s.busUv = at(4500000); }},
    {"over current", [](FwSourceSample &s) { s.ibusUa = at(1800000); }},
    {"over temperature", [](FwSourceSample &s) { s.connMilliC[0] = 61000; }},
    {"a gauge alert", [](FwSourceSample &s) { s.alert = true; }},
    {"the ticket withdrawn", [](FwSourceSample &s) { s.wanted = false; }},
  };
  for (const Drop &d : drops) {
    FirmwareSource fw;
    FwSourceSample s = live();
    CHECK(fw.step(s) == FwSourceWhy::ok, "granted before %s", d.name);
    d.edit(s);
    CHECK(fw.step(s) != FwSourceWhy::ok && !fw.granted(), "dropped within one pass: %s", d.name);
  }
  // a granted permit tolerates one slow codec cycle (6 s), not a stale reading beyond it; re-admission needs 2.5 s again
  FirmwareSource fw;
  FwSourceSample s = live();
  CHECK(fw.step(s) == FwSourceWhy::ok, "granted");
  s.busUv.ageMs = s.ibusUa.ageMs = 5000;
  CHECK(fw.step(s) == FwSourceWhy::ok, "held over readings 5 s old");
  s.busUv.ageMs = kFwSourceHoldMs + 1;
  CHECK(fw.step(s) == FwSourceWhy::vbusLow && !fw.granted(), "dropped past the 6 s hold window");
  s.busUv.ageMs = 5000;
  CHECK(fw.step(s) != FwSourceWhy::ok, "not re-admitted on 5 s old readings");
  s.busUv.ageMs = s.ibusUa.ageMs = 100;
  CHECK(fw.step(s) == FwSourceWhy::ok, "re-admitted on fresh readings");
}

static void testTemperatureLatch()
{
  FirmwareSource fw;
  FwSourceSample s = live();
  s.connMilliC[0] = 59000;
  CHECK(fw.step(s) == FwSourceWhy::ok, "59 C: granted");
  s.connMilliC[0] = 60000;
  CHECK(fw.step(s) == FwSourceWhy::hot && fw.hot(), "60 C trips");
  s.connMilliC[0] = 56000;
  CHECK(fw.step(s) == FwSourceWhy::hot, "56 C: still latched (release below 55 C)");
  s.connValid = 2;
  s.connMilliC[1] = 30000;
  CHECK(fw.step(s) == FwSourceWhy::hot && fw.hot(), "the cold second sensor cannot clear a missing hot first sensor");
  s.connValid = 0;
  CHECK(fw.step(s) != FwSourceWhy::ok && fw.hot(), "no reading keeps the latch (never cool)");
  fw.reset();
  s.connValid = 3;
  CHECK(fw.step(s) == FwSourceWhy::hot, "a new ticket does not clear the latch");
  s.wanted = false;
  s.connMilliC[0] = 54900;
  CHECK(fw.step(s) == FwSourceWhy::noRequest && !fw.hot(), "cooling releases the latch even with no ticket");
  s.wanted = true;
  CHECK(fw.step(s) == FwSourceWhy::ok, "54.9 C: granted again");
  // only the second thermistor valid and hot
  FirmwareSource two;
  FwSourceSample t = live();
  t.connValid = 2;
  t.connMilliC[0] = 0;
  t.connMilliC[1] = 65000;
  CHECK(two.step(t) == FwSourceWhy::hot, "connector 2 alone at 65 C trips");
}

static void testNotifyFields()
{
  uint8_t frame[16 + PIANO_MCA_DATA] = {};
  auto put = [&](unsigned off, uint32_t v) { for (unsigned i = 0; i < 4; ++i) frame[off + i] = uint8_t(v >> (8 * i)); };
  put(0, PIANO_MCA_OWNER);
  put(4, PIANO_MCA_TYPE_NOTIFY);
  put(12, 10);
  put(16, 1);
  uint32_t id = 0, value = 0;
  CHECK(piano_mca_notify_fields(frame, sizeof frame, &id, &value) && id == 10 && value == 1, "notification 10 data 1");
  CHECK(piano_mca_notify_fields(frame, 16, &id, &value) && id == 10 && value == 0, "a short frame: the ID, data 0");
  CHECK(!piano_mca_notify_fields(frame, 15, &id, &value), "too short for an ID");
  put(4, PIANO_MCA_TYPE_REQUEST);
  CHECK(!piano_mca_notify_fields(frame, sizeof frame, &id, &value), "an answer is not a notification");
  put(4, PIANO_MCA_TYPE_NOTIFY);
  put(0, PIANO_MCA_OWNER_PAN);
  CHECK(!piano_mca_notify_fields(frame, sizeof frame, &id, &value), "a port notification is not a charger notification");
  CHECK(!piano_mca_notify_fields(nullptr, 300, &id, &value), "null frame");
}

int main()
{
  testDecodeLive();
  testLiveGranted();
  testDenied();
  testHoldAndDrop();
  testTemperatureLatch();
  testNotifyFields();
  std::printf("fw_source_host: %d passed, %d failed\n", gPass, gFail);
  return gFail ? 1 : 0;
}
