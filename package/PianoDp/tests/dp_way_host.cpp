// SPDX-License-Identifier: GPL-2.0-or-later
// The display's way from the plug to its frames as a problem report shows it (DpWay.h, W-652): every place where it can stop without a
// picture is named, the log has a line per change and no more, a late answer about an older plug is dropped, and nothing tells which
// display it is.
#include "DpWay.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace pianodp;
static int failures;
static unsigned checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static PortEvent pan(uint16_t svid, uint8_t mux, uint8_t pin = 0, bool hpd = false, bool irq = false, uint8_t orientation = 0)
{
  uint8_t d[21]{};
  d[0] = 0x0c; d[1] = 0x80;
  d[8] = 0x16; d[10] = uint8_t(svid); d[11] = uint8_t(svid >> 8);
  d[13] = orientation; d[14] = mux;
  d[20] = uint8_t(pin | (hpd ? 0x40 : 0) | (irq ? 0x80 : 0));
  return decodePortEvent(d, sizeof d);
}
// The connector status of the report: a partner that is a device, its alternate mode configured, feeding the tablet with PD.
static const uint8_t kMonitor[9] = {0, 0, 0x4b, 0x40};

struct Log {
  DpWay way;
  std::vector<std::string> lines;
  void drain()
  {
    char line[200];
    unsigned n = 0;
    while (way.news(line, sizeof line)) { lines.push_back(line); CHECK(++n < 20); }
  }
  std::string take() { drain(); std::string all; for (auto &l : lines) all += l + "\n"; lines.clear(); return all; }
  std::string text(const uint8_t *status, uint64_t ms)
  {
    char b[DpWay::kText];
    pianoobserve::Text t{b, sizeof b};
    way.text(t, status, ms);
    CHECK(!t.truncated);
    return b;
  }
};
static bool has(const std::string &s, const char *p)
{
  const bool found = s.find(p) != std::string::npos;
  if (!found) std::printf("not in:\n%s-- %s\n", s.c_str(), p);
  return found;
}
#define HAS(s, p) CHECK(has(s, p))

static DpDiscovery good()
{
  DpDiscovery d;
  d.caps.revision = 0x14; d.caps.maxLanes = 4; d.caps.maxRateKhz = 810000;
  d.edidRead = DpEdidRead::Ok;
  d.edidLength = 256;
  for (auto &b : d.edidRaw) b = 'S';   // whatever the display is called
  d.modes.count = 7; d.modes.nativeWidth = 3840; d.modes.nativeHeight = 2160;
  d.training.status = DpTrainStatus::Trained; d.training.link.lanes = 2; d.training.link.rateKhz = 540000; d.training.attempts = 1;
  return d;
}
static void upToHpd(Log &l, uint64_t ms)
{
  l.way.notified(pan(0, kMuxUsb3), ms);
  l.way.notified(pan(kSvidDp, kMuxUsb3Dp, 4), ms + 700);
  l.way.notified(pan(kSvidDp, kMuxUsb3Dp, 4, true), ms + 900);
}
static void engine(Log &l, uint32_t turn, uint64_t ms, unsigned steps = 3)
{
  const DpStep all[] = {DpStep::Route, DpStep::Aux, DpStep::Edid};
  for (unsigned i = 0; i < steps; ++i) l.way.step(turn, all[i], ms + 10 * i);
}

static void wholeWay()
{
  Log l;
  HAS(l.text(nullptr, 5), "at=none waits=no word from the port's firmware since the start plug=0\npartner: not known");
  CHECK(l.take().empty());
  upToHpd(l, 10000);
  engine(l, l.way.turn(), 11000);
  l.way.discovered(l.way.turn(), DpDiscoveryStatus::Trained, good(), nullptr, 11100);
  l.way.running(l.way.turn(), 3840, 2160, 30, 11200);
  l.way.frame(l.way.turn(), 11240);
  const std::string t = l.text(kMonitor, 20000);
  HAS(t, "display: at=frames waits=- plug=1 plugged_ms=10000\n");
  HAS(t, "partner: UFP usb=0 alt_mode=1 power=to us (PD)\n");
  HAS(t, "pins: svid=0xff01 mode=USB3 + DP pin=D lanes=2 side=normal hpd=1 irqs=0 told=3 unread=0\n");
  HAS(t, "steps_ms: plug=0 mode=700 hpd=900 route=1000 aux=1010 edid=1020 link=1100 stream=1200 frames=1240\n");
  HAS(t, "sink: tries=1 dpcd=1.4 aux=");
  HAS(t, "edid_bytes=256 modes=7 native=3840x2160\n");
  HAS(t, "link: trained=1 lanes=2 rate_khz=540000 attempts=1\nmode: 3840x2160@30\nstops=0\n");
  CHECK(t.find("SSS") == std::string::npos);
  const std::string log = l.take();
  HAS(log, "+700 ms mode (pin D, USB3 + DP)\n+900 ms hpd\n+1000 ms route\n+1010 ms aux\n+1020 ms edid\n"
           "+1100 ms link (2 lanes at 540000 kHz, 7 modes)\n+1200 ms stream (3840x2160@30)\n+1240 ms frames\n");
  // Nothing new: no line, however often the worker looks, the display asks for attention or its frames come.
  for (unsigned i = 0; i < 100; ++i) {
    l.way.notified(pan(kSvidDp, kMuxUsb3Dp, 4, true, i & 1), 20000 + i);
    l.way.frame(l.way.turn(), 20000 + i);
    l.way.policy(l.way.turn(), nullptr, 20000 + i);
    l.way.discovered(l.way.turn(), DpDiscoveryStatus::Ignored, good(), nullptr, 20000 + i);
  }
  CHECK(l.take().empty());
  HAS(l.text(kMonitor, 30000), "irqs=50 told=103");
  // Another mode: its stream and its first frame again, and no stop.
  l.way.running(l.way.turn(), 1920, 1080, 60, 31000);
  CHECK(l.take() == "+21000 ms stream (1920x1080@60)\n");
  l.way.frame(l.way.turn(), 31030);
  CHECK(l.take() == "+21030 ms frames\n");
  // Out: what was reached stays readable.
  const uint32_t old = l.way.turn();
  l.way.notified(pan(0, kMuxNone), 40000);
  HAS(l.text(nullptr, 41000), "at=none waits=nothing is plugged in");
  HAS(l.text(nullptr, 41000), "stops=1 last: after=frames why=unplugged ago_ms=1000 plug=1\n");
  CHECK(l.take() == "stopped after frames: unplugged\n");
  l.way.discovered(old, DpDiscoveryStatus::Disconnected, good(), nullptr, 40100);
  CHECK(l.take().empty());
  // The next one begins anew; what the worker still says of the old one is dropped.
  l.way.notified(pan(kSvidDp, kMuxDp4, 3, true), 50000);
  engine(l, old, 50010);
  l.way.running(old, 1, 1, 1, 50020);
  l.way.refused(0, "stale", 50020);
  HAS(l.text(kMonitor, 50100), "at=hpd waits=our own next step plug=2 plugged_ms=100");
  HAS(l.text(kMonitor, 50100), "steps_ms: plug=0 mode=0 hpd=0\n");
}

// Each place where the port's side can stop says so, in the state and once in the log.
static void portStops()
{
  const struct { PortEvent e; const char *why; } stops[] = {
    {pan(0, kMuxUsb3), "the firmware has not entered DisplayPort mode"},
    {pan(0x8087, kMuxTunnel), "the port is in USB4/Thunderbolt mode"},
    {pan(kSvidDp, kMuxDp4, 0, true), "no pin assignment yet"},
    {pan(kSvidDp, kMuxDp4, 1, true), "pin assignment A or B is not driven"},
    {pan(kSvidDp, kMuxUsb3Dp, 3, true), "the pin assignment does not match the port's lanes"},
    {pan(kSvidDp, kMuxDp4, 3, true, false, 2), "the plug's side is not known"},
    {pan(kSvidDp, kMuxDp4, 3), "HPD is low: the display does not ask for a picture"},
  };
  for (const auto &s : stops) {
    Log l;
    l.way.notified(s.e, 1000);
    HAS(l.text(kMonitor, 9000), (std::string("waits=") + s.why).c_str());
    HAS(l.take(), s.why);
    l.way.notified(s.e, 2000);
    CHECK(l.take().empty());
  }
  Log l;
  upToHpd(l, 1000);
  l.way.notified(pan(kSvidDp, kMuxUsb3Dp, 4), 3000);
  HAS(l.text(kMonitor, 3500), "at=mode waits=HPD is low");
  HAS(l.take(), "stopped after hpd: the display took HPD back\n");
  l.way.notified(pan(0, kMuxUsb3), 4000);
  HAS(l.text(kMonitor, 4500), "at=plug waits=the firmware has not entered DisplayPort mode plug=1");
  HAS(l.text(kMonitor, 4500), "stops=2 last: after=mode why=the firmware left DisplayPort mode ago_ms=500 plug=1");
  l.way.notified(decodePortEvent(nullptr, 0), 4600);
  HAS(l.text(kMonitor, 4700), "unread=1");
  PortEvent other = pan(kSvidDp, kMuxDp4, 3, true);
  other.port = 1;
  l.way.notified(other, 4800);
  HAS(l.text(kMonitor, 4900), "at=plug");
}

static void ourStops()
{
  struct Stop { DpDiscoveryStatus status; unsigned steps; const char *at, *why; void (*set)(DpDiscovery &); };
  const Stop stops[] = {
    {DpDiscoveryStatus::RouteError, 0, "hpd", "the clock of the PHY", [](DpDiscovery &) {}},
    {DpDiscoveryStatus::CapsError, 1, "route", "AUX: the display does not answer", [](DpDiscovery &d) { d.training.auxStatus = DpAuxStatus::Timeout; }},
    {DpDiscoveryStatus::TopologyError, 2, "aux", "an adapter or a dock that has no display", [](DpDiscovery &) {}},
    {DpDiscoveryStatus::EdidError, 2, "aux", "the EDID cannot be read", [](DpDiscovery &d) { d.edidRead = DpEdidRead::AuxError; }},
    {DpDiscoveryStatus::EdidError, 2, "aux", "the EDID is not valid", [](DpDiscovery &d) { d.edidRead = DpEdidRead::InvalidEdid; }},
    {DpDiscoveryStatus::TrainError, 3, "edid", "link training: no clock recovery", [](DpDiscovery &d) { d.training.status = DpTrainStatus::ClockRecoveryFailed; }},
    {DpDiscoveryStatus::Probed, 3, "edid", "only read (machdep.piano_usbc.dp=1)", [](DpDiscovery &) {}},
    {DpDiscoveryStatus::HpdLost, 1, "route", "the port changed meanwhile", [](DpDiscovery &) {}},
  };
  for (const auto &s : stops) {
    Log l;
    upToHpd(l, 1000);
    DpDiscovery d = good();
    s.set(d);
    // The same again and again, as the retries do: one line.
    for (unsigned i = 0; i < 5; ++i) {
      engine(l, l.way.turn(), 2000 + 100 * i, s.steps);
      l.way.discovered(l.way.turn(), s.status, d, "the clock of the PHY", 2050 + 100 * i);
      l.drain();
    }
    HAS(l.text(kMonitor, 3000), (std::string("at=") + s.at + " waits=" + s.why).c_str());
    HAS(l.text(kMonitor, 3000), "tries=5");
    HAS(l.text(kMonitor, 3000), "stops=1 ");
    const std::string log = l.take();
    HAS(log, (std::string("stopped after ") + s.at + ": " + s.why + "\n").c_str());
    CHECK(log.find(s.why) == log.rfind(s.why));
    // And then it works after all.
    engine(l, l.way.turn(), 4000);
    l.way.discovered(l.way.turn(), DpDiscoveryStatus::Trained, good(), nullptr, 4100);
    HAS(l.text(kMonitor, 4200), "at=link waits=our own next step");
  }

  Log l;
  upToHpd(l, 1000);
  engine(l, l.way.turn(), 2000);
  l.way.discovered(l.way.turn(), DpDiscoveryStatus::Trained, good(), nullptr, 2100);
  l.take();
  static const char busy[] = "the output is busy";
  for (unsigned i = 0; i < 50; ++i) { l.way.refused(l.way.turn(), busy, 2200 + 500 * i); l.drain(); }
  CHECK(l.take() == "stopped after link: the output is busy\n");
  HAS(l.text(kMonitor, 30000), "at=link waits=the output is busy");
  l.way.running(l.way.turn(), 1920, 1080, 60, 30100);
  HAS(l.text(kMonitor, 30200), "at=stream waits=our own next step");
  l.way.frame(l.way.turn(), 30300);
  l.take();
  // The display sleeps and wakes.
  static const char sleeps[] = "the display sleeps";
  l.way.policy(l.way.turn(), sleeps, 40000);
  HAS(l.text(kMonitor, 40100), "at=hpd waits=the display sleeps");
  CHECK(l.take() == "stopped after frames: the display sleeps\n");
  l.way.policy(l.way.turn(), sleeps, 41000);
  CHECK(l.take().empty());
  l.way.policy(l.way.turn(), nullptr, 50000);
  engine(l, l.way.turn(), 50010, 1);
  HAS(l.text(kMonitor, 50100), "at=route waits=our own next step");
  l.way.ended(l.way.turn(), "a live switch changed", 50200);
  l.way.ended(l.way.turn(), "a live switch changed", 50300);
  HAS(l.text(kMonitor, 50300), "stops=3 last: after=route why=a live switch changed ago_ms=100");
}

// The resolutions macOS asked for: the last one is told after an unplug too.
static void choices()
{
  Log l;
  upToHpd(l, 1000);
  l.take();
  CHECK(l.text(kMonitor, 1500).find("changes=") == std::string::npos);
  l.way.chose(3840, 2160, 60, "taken", 2000);
  CHECK(l.take() == "macOS chose 3840x2160@60: taken\n" && l.take().empty());
  l.way.chose(1920, 1080, 60, "failed: the link went down", 3000);
  l.way.notified(pan(0, kMuxNone, 0, false, false, 0), 4000);
  HAS(l.text(kMonitor, 5000), "\nchanges=2 last: 1920x1080@60 failed: the link went down ago_ms=2000\nstops=1 ");
  l.drain();
}

// The longest of everything still fits the reading.
static void longest()
{
  Log l;
  DpDiscovery d = good();
  d.training.auxStatus = DpAuxStatus::ShortTransfer;
  d.caps.maxRateKhz = d.training.link.rateKhz = UINT32_MAX;
  d.capsRetries = 255;
  l.way.notified(pan(kSvidDp, kMuxUsb3Dp, 4, true, true, 1), 1);
  engine(l, l.way.turn(), UINT64_MAX / 2);
  l.way.discovered(l.way.turn(), DpDiscoveryStatus::Trained, d, nullptr, UINT64_MAX / 2);
  l.way.running(l.way.turn(), 65535, 65535, 65535, UINT64_MAX / 2);
  l.way.frame(l.way.turn(), UINT64_MAX / 2);
  const std::string why(120, 'x');
  l.way.ended(l.way.turn(), why.c_str(), UINT64_MAX / 2);
  l.way.chose(65535, 65535, 65535, why.c_str(), 1);
  const size_t size = l.text(kMonitor, UINT64_MAX - 1).size();
  std::printf("the longest reading: %zu of %zu bytes\n", size, DpWay::kText);
  CHECK(size > 300 && size < DpWay::kText);
}

int main()
{
  wholeWay();
  portStops();
  ourStops();
  choices();
  longest();
  std::printf("PianoDp display way: %u checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
