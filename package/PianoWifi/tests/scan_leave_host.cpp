// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// What the Wi-Fi menu gets when it is opened after quiet minutes, and after a scan that a leave cut off (W-645, 2027-01-02):
// airportd's requests, the radio thread's scan slot and the firmware's scan on one virtual clock. The driver's own functions run here: scan_leave_sources.py takes
// the slot (bgScanTurn, cancelBgScan, nameScanTurn, userStopScans), the requests and the front end's completion out of the sources;
// the tickets, the parts, the list, its ages and apple80211's requests and answers are the real headers. Models: the firmware (both
// radios at once, home visits on the association's own band only: the tablet's scans of all 36 channels took 4.0 s, and 7.8 s beside
// an association on 5 GHz), level 7's loop around the slot, publishScan's commit and the request's few lines of glue.
//   python3 scan_leave_sources.py $T/scan_leave.inc && c++ -std=c++20 -Wall -Wextra -Werror -I.. -I../../include -I$T scan_leave_host.cpp
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "WifiApple80211.h"
#include "WifiAssocSnapshot.h"
#include "WifiNameScan.h"
#include "WifiScanLog.h"
#include "WifiScanRefresh.h"
#include "WifiUserControl.h"

using namespace pianowifi;
namespace apple = pianowifi::a80211;

static int failures;
static const char *scenario = "";
#define CHECK(c) \
  do { \
    if (!(c)) { \
      ++failures; \
      std::printf("FAILED %s, line %d: %s\n", scenario, __LINE__, #c); \
    } \
  } while (0)

// ------------------------------------------------------------------------------------------------- what the slice stands on
static uint64_t clockMs;
static uint64_t nowMs() { return clockMs; }
static uint64_t scanTimeNs() { return clockMs * 1000000; }
struct IOLock { int held = 0; };
static void (*meanwhile)();   // what another thread does just before the radio's thread takes the next lock
static void IOLockLock(IOLock *l)
{
  if (auto f = meanwhile) {
    meanwhile = nullptr;
    f();
  }
  CHECK(!l->held++);
}
static void IOLockUnlock(IOLock *l) { CHECK(!--l->held); }
struct IOService { void removeProperty(const char *) {} };
static void note(const char *, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *, ...) {}
static void workKick() {}

enum { kLinkRuns = 1, kLinkStopped };
struct LinkModel {
  ScanList scan;
  WmiScanRequest request;
  ChanList chanList;
  struct { uint32_t vdevId = 0; } options;
  int step = kLinkRuns;
};
static LinkModel gLink;
static Sta gSta;
static struct { uint32_t scanWaitMs = 12000; bool regSnap = true, sleepOff = true, sleepScans = true, apple80211 = true; uint32_t reg11d = 0; } gArgs;
static struct { ScanList bgScanList; } storage, *gTransport = &storage;
static struct { void roundComplete() {} } *gReg11d;
static constexpr uint32_t kReg11dModeHost = 2;
static volatile uint32_t gStopRequested, gSleeps, gWakes, gRadioUsable = 1;
static uint32_t gScanWake, gStaProfileGeneration;
static WifiUserControl gUserControl;
static WifiJoinRequest gJoinRequest;
static IOLock scanLock, profileLock, *gScanLock = &scanLock, *gProfileLock = &profileLock;
static WifiScanRefresh gScanRefresh;
static ScanNames gScanNames;
static NameScan gNameScan;
static uint8_t gNameScanOut[2048], gL8Out[2048];
static uint32_t gNameScanProbes;
static bool gChipDead;
enum : uint32_t { kBgScanNone = 0, kBgScanArmed, kBgScanSent, kBgScanOver };
static uint32_t gBgScan, gBgScanIdNow, gBgScanCount;
static uint64_t gBgScanNext, gBgScanSendBy, gBgScanQuickUntil;
[[maybe_unused]] static uint64_t gBgScanAt;
static WifiScanFlight gBgScanFlight;
static WifiScanRecovery gBgScanRecovery;
static WmiScanRequest gBgScanRequest;
static WmiScanCoverage gBgScanCoverage;
static WifiScanLog gScanLog;
static constexpr uint32_t kBgScanIdleS = 120, kBgScanQuickS = 30, kBgScanQuickMs = 600000;
static bool gBgSuspectSet, gBgScanResetList;
static uint8_t gBgSuspect[6];
#if __has_include("WifiScanPart.h")
#include "WifiScanPart.h"
[[maybe_unused]] static ScanChannels gBgScanPart;
[[maybe_unused]] static bool gBgScanPartArmed;
#endif
static uint32_t homeFreq;   // the association's channel, 0 without one

// The firmware: one scan at a time, its 2.4 GHz and its 5 GHz channels side by side; its stop is answered 20 ms later. 5 ms to tune.
struct Air { std::string name; uint8_t id; uint32_t freq; bool hidden = false, on = true, deaf = false; };
static std::vector<Air> air;
struct Lane { uint32_t at = 0; uint64_t next = 0; };
static struct Firmware {
  bool running = false, refuse = false, passive = true;
  Lane lanes[2];
  uint64_t stopAt = 0;
  unsigned started = 0, stopped = 0, visits = 0, probesOnRadar = 0;
  uint64_t away = 0, longest = 0, shortestHome = ~0ull;   // the association's radio away from its channel, in ms
} firmware;
static bool radar(uint32_t freq) { return freq >= 5260 && freq <= 5720; }

static int linkSendWmi(LinkModel &, const uint8_t *message, uint32_t length)
{
  const uint32_t id = wmiEventId(message, length);
  if (id == kWmiCmdStopScan) {
    ++firmware.stopped;
    firmware.stopAt = clockMs + 20;
    return 1;
  }
  CHECK(id == kWmiCmdStartScan && !firmware.running);
  ++firmware.started;
  firmware.running = true;
  firmware.stopAt = 0;
  uint32_t size = 0;
  const uint8_t *fixed = wmiFind(message + kWmiCmdHeaderBytes, length - kWmiCmdHeaderBytes, kWmiTagStartScanCmd, &size);
  CHECK(fixed);
  firmware.passive = wmiGet(fixed, 14) & kWmiScanFlagPassive;
  // Linux sends an active scan with one entry to look for, without a name.
  CHECK(firmware.passive || (wmiGet(fixed, 18) && wmiGet(fixed, 19)));
  firmware.lanes[0] = firmware.lanes[1] = {0, clockMs + 10};
  return 1;
}
static void stopFirmwareScan(uint32_t) {}

static std::vector<uint8_t> beacon(const Air &a, bool answer)
{
  const std::string name = a.hidden && !answer ? "" : a.name;
  std::vector<uint8_t> f(kDot11HeaderBytes + kDot11BeaconFixedBytes, 0);
  f[0] = answer ? kDot11SubtypeProbeResponse : kDot11SubtypeBeacon;
  f[16] = 2;
  f[21] = a.id;
  f[kDot11HeaderBytes + 8] = 100;
  f[kDot11HeaderBytes + 10] = 1;
  f.push_back(kDot11ElementSsid);
  f.push_back(uint8_t(name.size()));
  f.insert(f.end(), name.begin(), name.end());
  f.insert(f.end(), {kDot11ElementRates, 1, 0x8c});
  return f;
}

static void visit(Lane &lane, uint32_t freq);
static void firmwareTick()
{
  if (!firmware.running) return;
  const auto end = [](bool completed) {
    firmware.running = false;
    gBgScanFlight.done = true;
    gBgScanFlight.completed = completed;
  };
  if (firmware.stopAt && clockMs >= firmware.stopAt) return end(false);
  if (firmware.stopAt) return;
  if (firmware.refuse) return end(false);
  bool over = true;
  for (uint32_t band = 0; band < 2; ++band) {
    Lane &lane = firmware.lanes[band];
    const auto mine = [&] { return (gBgScanRequest.channels[lane.at] > 4900) == bool(band); };
    while (lane.at < gBgScanRequest.channelCount && !mine()) ++lane.at;
    if (lane.at < gBgScanRequest.channelCount && clockMs >= lane.next) visit(lane, gBgScanRequest.channels[lane.at++]);
    while (lane.at < gBgScanRequest.channelCount && !mine()) ++lane.at;
    over = over && lane.at == gBgScanRequest.channelCount && clockMs >= lane.next;
  }
  if (over) end(true);
}
static void visit(Lane &lane, uint32_t freq)
{
  gBgScanFlight.started = true;
  ++firmware.visits;
  if (!firmware.passive && radar(freq)) ++firmware.probesOnRadar;
  gBgScanCoverage.visit(gBgScanRequest, freq);
  const uint64_t dwell = firmware.passive ? gBgScanRequest.dwellPassiveMs : gBgScanRequest.dwellActiveMs;
  const bool home = homeFreq && (homeFreq > 4900) == (freq > 4900);
  lane.next = clockMs + 5 + dwell + (home ? gBgScanRequest.minRestMs : 0);
  if (home) {
    firmware.away += dwell;
    firmware.longest = std::max(firmware.longest, dwell);
    firmware.shortestHome = std::min<uint64_t>(firmware.shortestHome, gBgScanRequest.minRestMs);
  }
  for (const Air &a : air) {
    if (!a.on || a.deaf || a.freq != freq) continue;
    bool asked = false;
    for (uint32_t k = 0; gBgScanRequest.ssids && k < gBgScanRequest.ssidCount; ++k)
      asked = asked || std::string(reinterpret_cast<const char *>(gBgScanRequest.ssids[k].bytes), gBgScanRequest.ssids[k].length) == a.name;
    const auto frame = beacon(a, asked);
    WmiMgmtRx rx;
    rx.frame = frame.data();
    rx.bytes = uint32_t(frame.size());
    rx.freq = freq;
    rx.channel = dot11ChannelOfFreq(freq);
    rx.signalDbm = -50;
    if (gBgScanFlight.collecting()) CHECK(scanAdd(gTransport->bgScanList, rx, scanTimeNs()));
  }
}

static ScanList property;   // "piano-wifi-scan"
static bool radioStopping();
static bool scanPowerAvailable();
static bool publishScan(IOService *, const ScanList &list, bool, bool, bool found, bool idle)
{
  IOLockLock(gProfileLock);
  IOLockLock(gScanLock);
  const bool committed = gJoinRequest.permitsRefresh(gStaProfileGeneration, idle, nowMs()) &&
                         (idle || gUserControl.allowed(gUserControl.read())) && scanPowerAvailable();
  if (committed) {
    property = list;
    gScanRefresh.finished(nowMs(), true, found);
  }
  IOLockUnlock(gScanLock);
  IOLockUnlock(gProfileLock);
  return committed;
}

// The front end: the members the slice uses, and the request's glue (PianoWifi80211::apple80211).
using thread_call_param_t = void *;
static uint64_t mach_continuous_time() { return clockMs * 1000000; }
static void absolutetime_to_nanoseconds(uint64_t at, uint64_t *ns) { *ns = at; }
extern "C" void piano_wifi_assoc_scan_status(struct piano_wifi_scan_status *out);
#define note80211(...) ((void)0)
struct PianoWifi80211 {
  IOLock sync, lock, *fSyncLock = &sync, *fLock = &lock;
  apple::State state, *fState = &state;
  apple::ScanCompletions fScanCompletions;
  int fScanDoneCall = 0, fAirportdPid = 1;
  uint64_t fScanEpoch = 0, fScanNotified = 0, tickAt = 0;
  bool fScanDeferred = false;
  alignas(8) uint8_t scratch[apple::kScratchBytes];
  std::vector<uint32_t> events;

  PianoWifi80211() { apple::reset(state); }
  bool stopping() const { return false; }
  void arm(int, unsigned ms) { tickAt = clockMs + ms; }
  int postEvent(uint32_t code, const apple::LinkEvent & = {}, const piano_wifi_scan_status * = nullptr)
  {
    events.push_back(code);
    return 0;
  }
  void refreshScanLocked()
  {
    fScanDeferred = false;
    state.scan.count = property.count;
    for (uint32_t i = 0; i < property.count; ++i) {
      const ScanEntry &e = property.entries[i];
      apple::Bss &b = state.scan.bss[i];
      b = {};
      std::memcpy(b.bssid, e.bssid, 6);
      std::memcpy(b.ssid, e.ssidRaw, e.ssidLength);
      b.ssidLength = e.ssidLength;
      b.hidden = e.hidden;
      b.channel = e.channel;
      b.freq = e.freq;
      b.rssi = e.rssi;
      b.heardNs = e.heardNs;
    }
  }
  static void scanDoneTick(thread_call_param_t p, thread_call_param_t);
  void postScanPublication(const piano_wifi_scan_status &scan);
  void syncScanPublication();
};

#include "scan_leave.inc"

// ----------------------------------------------------------------------------------------------------------------- the tablet
struct Tablet {
  PianoWifi80211 front;
  IOService service;
  bool station = false, stopping = false;
  uint64_t stationEnds = 0, joinedAt = 0;
  std::string joined;
  unsigned joins = 0;

  apple::Answer set(int type, void *data = nullptr, uint32_t bytes = 0)
  {
    const apple::UserIo io{nullptr,
                           [](void *, uint64_t from, void *to, uint32_t n) { std::memcpy(to, reinterpret_cast<void *>(from), n); return 0; },
                           [](void *, const void *from, uint64_t to, uint32_t n) { std::memcpy(reinterpret_cast<void *>(to), from, n); return 0; }};
    apple::Req rq{};
    rq.type = type;
    rq.data = reinterpret_cast<uintptr_t>(data);
    rq.length = bytes;
    front.state.nowNs = scanTimeNs();
    return apple::handle(front.state, {"host", "model", "en0"}, type != apple::kScanResult, rq, io, front.scratch);
  }
  void associate(const std::string &name)
  {
    for (const Air &a : air) {
      if (a.name != name) continue;
      apple::Association next;
      next.associated = next.authorized = true;
      next.bssid[0] = gSta.bssid[0] = 2;
      next.bssid[5] = gSta.bssid[5] = a.id;
      apple::observeAssociation(front.state, next, true, true);
      station = true;
      homeFreq = gSta.choice.freq = a.freq;
      joined = name;
      joinedAt = gSta.associatedAt = clockMs;
      gSta.step = kStaAssociated;
      gSta.authorized = true;
      gSta.disconnect = 0;
      gJoinRequest.finish(gJoinRequest.generation, 1, clockMs, 0);
      ++joins;
    }
  }
  // The association is over for macOS at once; the station's teardown takes 120 ms.
  void ends()
  {
    front.state.nowNs = scanTimeNs();
    apple::observeAssociation(front.state, apple::Association{}, !gUserControl.radioStop(), true);
    gSta.authorized = false;
    stationEnds = clockMs + 120;
  }
  void leave(bool flush = false)
  {
    uint32_t request[3] = {1, 8, flush};
    CHECK(set(apple::kDisassociate, request, sizeof request).effects == apple::kDoDisassociate);
    gUserControl.disconnect();
    gJoinRequest.cancel();
    if (station) ends();
  }
  void lost()
  {
    gSta.disconnect = kStaDiscBeaconMiss;
    std::memcpy(gBgSuspect, gSta.bssid, 6);
    gBgSuspectSet = true;
    ends();
  }
  void wifiOff()
  {
    gUserControl.setPower(false);
    gJoinRequest.cancel();
    front.state.power = false;
    if (station) ends();
  }
  void askJoin()   // SET 20
  {
    gUserControl.join();
    gJoinRequest.accept(gJoinRequest.generation + 1, clockMs, 0);
  }

  void level7()
  {
    if (gUserControl.radioStop()) {
      if (gBgScan == kBgScanSent && !stopping) userStopScans();
      stopping = true;
      return;
    }
    if (station) {
      if (!stopping && gUserControl.pending(gUserControl.read())) {
        userStopScans();
        stopping = true;
      }
      const bool safe = !stopping && gUserControl.allowed(gUserControl.read()) && gSta.authorized && !gJoinRequest.canStart(clockMs);
      bgScanTurn(&service, clockMs, false, safe);
      if (!stationEnds || clockMs < stationEnds) return;
      cancelBgScan(clockMs);
#ifdef SCAN_LEAVE_HEARD
      scanHeardUntilNow(gLink.scan, gSta.bssid, scanTimeNs());
#endif
      gUserControl.stopped(gUserControl.read());
      gSta.step = kStaIdle;
      gSta.associatedAt = 0;
      station = stopping = false;
      homeFreq = 0;
      stationEnds = 0;
      return;
    }
    const bool joining = gUserControl.allowed(gUserControl.read()) && gJoinRequest.canStart(clockMs);
    if (joining && gBgScan != kBgScanSent) {
      gJoinRequest.consume(clockMs);
      gStaProfileGeneration = gJoinRequest.generation;
      wantsAt = clockMs + 600;
    }
    if (joining && gBgScan == kBgScanSent) cancelBgScan(clockMs);
    if (wantsAt && clockMs >= wantsAt) {
      wantsAt = 0;
      associate(wanted);
      return;
    }
    gUserControl.stopped(gUserControl.read());
    if (!wantsAt) bgScanTurn(&service, clockMs, true, !joining, true);
  }
  uint64_t wantsAt = 0;
  std::string wanted = "home";

  void until(uint64_t at)
  {
    for (; clockMs < at; clockMs += 5) {
      firmwareTick();
      level7();
      if (front.tickAt && clockMs >= front.tickAt) {
        front.tickAt = 0;
        PianoWifi80211::scanDoneTick(&front, nullptr);
      }
      if (clockMs % 1000 == 0) {
        IOLockLock(front.fSyncLock);
        front.syncScanPublication();
        IOLockUnlock(front.fSyncLock);
      }
    }
  }

  std::vector<std::string> read()
  {
    std::vector<std::string> names;
    alignas(8) static uint8_t record[sizeof(apple::ScanResult)];
    front.state.cursor = 0;
    while (!set(apple::kScanResult, record, sizeof record).error) {
      const auto &b = front.state.scan.bss[front.state.cursor - 1];
      names.emplace_back(reinterpret_cast<const char *>(b.ssid), b.ssidLength);
    }
    return names;
  }

  struct Result { uint64_t ms; std::vector<std::string> names; bool has(const char *n) const { for (auto &x : names) if (x == n) return true; return false; } };
  // Apple80211Scan: the request, the wait for SCAN_DONE, the results.
  enum Band { kAll, kBand24, kBand5, kOne, kSix };
  void send(const char *name = nullptr, Band band = kAll)
  {
    IOLockLock(front.fLock);
    piano_wifi_scan_status status;
    piano_wifi_assoc_scan_status(&status);
    front.fScanEpoch = status.epoch;
    front.refreshScanLocked();
    CHECK(set(apple::kScanReq).effects == apple::kDoScanStarted);
    // SCAN_REQ as 27.3's __getScanData writes it.
    alignas(8) static uint8_t request[5528];
    std::memset(request, 0, sizeof request);
    const auto put = [](uint32_t at, uint32_t v) { std::memcpy(request + at, &v, 4); };
    put(0x34, 1);
    if (name) {
      put(0x10, uint32_t(std::strlen(name)));
      std::memcpy(request + 0x14, name, std::strlen(name));
    }
    uint32_t count = 0;
    const auto channel = [&](uint32_t number, uint32_t flags) {
      put(0x48 + count * 12, 1);
      put(0x4c + count * 12, number);
      put(0x50 + count * 12, flags);
      put(0x44, ++count);
    };
    if (band == kBand24) for (uint32_t c : {1, 6, 11, 2, 3, 4, 5, 7, 8, 9, 10}) channel(c, 0xa);
    if (band == kBand5)
      for (uint32_t c : {36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165})
        channel(c, 0x12);
    if (band == kOne) channel(40, 0x12);
    if (band == kSix) for (uint32_t c : {1, 5, 9, 37}) channel(c, 0x2002);
    const apple::UserIo io{nullptr,
                           [](void *, uint64_t from, void *to, uint32_t n) { std::memcpy(to, reinterpret_cast<void *>(from), n); return 0; },
                           nullptr};
    apple::Req rq{};
    rq.type = apple::kScanReq;
    rq.data = reinterpret_cast<uintptr_t>(request);
    rq.length = sizeof request;
    apple::ScanAsk ask, probe;
    apple::scanReqInfo(rq, io, ask, front.scratch);
    CHECK(ask.scanType == 1 && ask.nameCount == (name ? 1u : 0u));
    const uint32_t probes = apple::scanAskProbes(front.state, ask, probe);
    const uint64_t ticket = probes ? piano_wifi_assoc_request_scan_names(front.fScanEpoch, &probe.names[0][0], probe.nameLength, probes)
#ifdef SCAN_PARTS
                                   : piano_wifi_assoc_request_scan(front.fScanEpoch, ask.channels);
#else
                                   : piano_wifi_assoc_request_scan(front.fScanEpoch);
#endif
    const auto end = apple::scanEndKind(ask.scanType, ticket, probes != 0);
    if (front.fScanCompletions.start(front.fScanEpoch, clockMs + apple::scanEndWaitMs(end), ticket)) front.arm(0, 100);
    IOLockUnlock(front.fLock);
  }
  Result wait(uint64_t from)
  {
    const size_t seen = front.events.size();
    for (;;) {
      for (size_t i = seen; i < front.events.size(); ++i)
        if (front.events[i] == apple::kEvScanDone) return {clockMs - from, read()};
      if (clockMs > from + 20000) { CHECK(!"SCAN_DONE came"); return {}; }
      until(clockMs + 5);
    }
  }
  Result scan(const char *name = nullptr, Band band = kAll)
  {
    const uint64_t from = clockMs;
    send(name, band);
    return wait(from);
  }
  // One opening of the menu: the 2.4 GHz channels, then the 5 GHz ones; each answer's time counts from the opening.
  struct Menu { Result first, second; };
  Menu menu()
  {
    const uint64_t from = clockMs;
    Menu m;
    send(nullptr, kBand24);
    m.first = wait(from);
    send(nullptr, kBand5);
    m.second = wait(from);
    return m;
  }
};

// Joined since 300 s, the list as old as that.
static constexpr uint64_t kJoinedAt = 20000, kMenu = 346000;
static Tablet *fresh(const char *name, uint32_t homeAt = 5240)
{
  scenario = name;
  clockMs = 10000;
  gLink = {};
  gSta = {};
  storage = {};
  property = {};
  gUserControl = {};
  gJoinRequest = {};
  gJoinRequest.cancel();   // airportd owns the joins: none waits
  gScanRefresh = {};
  gScanNames = {};
  gNameScan = {};
  gBgScan = gBgScanIdNow = gBgScanCount = 0;
  gBgScanNext = gBgScanSendBy = gBgScanQuickUntil = 0;
  gBgScanFlight = {};
  gBgScanRecovery = {};
  gBgSuspectSet = gBgScanResetList = false;
  firmware = {};
  homeFreq = 0;
  // The tablet's list: 11 channels at 2.4 GHz and 25 at 5 GHz, 16 of them radar channels.
  for (uint32_t f : kAssocChannels24) if (f <= 2462) gLink.chanList.entry[gLink.chanList.count++].freq = f;
  for (uint32_t f : kAssocChannels5) {
    auto &e = gLink.chanList.entry[gLink.chanList.count++];
    e.freq = f;
    e.info = radar(f) ? kWmiChanInfoPassive | kWmiChanInfoDfs : 0;
  }
  for (uint32_t i = 0; i < gLink.chanList.count; ++i) gLink.request.channels[gLink.request.channelCount++] = gLink.chanList.entry[i].freq;
  air = {{"home", 1, homeAt}, {"cafe", 2, 2437}, {"office", 3, 5180}, {"secret", 4, 2412, true}};
  static Tablet t;
  t.~Tablet();
  new (&t) Tablet;
  const auto first = t.scan();
  CHECK(first.names.size() == 4 && first.has("home"));
  t.until(kJoinedAt);
  t.askJoin();
  t.until(kJoinedAt + 2000);
  CHECK(t.station && t.joins == 1);
  return &t;
}

// The log: the menu opens, its scan starts, a click on the joined network leaves half a second later; a scan follows at once, and
// the saved network is clicked 1.4 s and 5 s after the leave (a scan for its name, then one of everything).
static void testMenuLeaveJoin(bool flush)
{
  Tablet &t = *fresh(flush ? "the log's sequence, the leave clears the cache" : "the log's sequence");
  t.until(kMenu);
  const unsigned before = firmware.started;
  t.send();
  t.until(kMenu + 490);
  CHECK(firmware.started > before && firmware.running);
  const unsigned cut = firmware.started;
  const size_t done = t.front.events.size();
  t.leave(flush);
  t.until(clockMs + 300);
  CHECK(t.front.events.size() == done);   // the scan that was cut off is not the menu's answer
  CHECK(firmware.started == cut + 1);     // the idle radio looks again, once
  const auto menu = t.wait(kMenu);
  CHECK(menu.ms <= WifiScanRefresh::kWaitMs + 100 && menu.names.size() == 4 && menu.has("home"));
  const unsigned after = firmware.started;
  const auto again = t.scan();             // within the cooldown of that scan: the list it left, at once
  CHECK(again.ms <= 200 && again.has("home") && again.names.size() == 4 && firmware.started == after);
  t.askJoin();
  t.until(clockMs + 1500);
  CHECK(t.station && t.joins == 2);
}

static void testJoinAt(uint64_t after, bool named)
{
  Tablet &t = *fresh(named ? "a click on the network after the leave" : "a scan of everything after the leave");
  t.until(kMenu);
  t.send();
  t.until(kMenu + 490);
  t.leave();
  t.until(clockMs + after);
  const auto got = t.scan(named ? "home" : nullptr);
  CHECK(got.has("home") && got.ms <= WifiScanRefresh::kWaitMs + 100);
}

// Nobody scanned before the leave: the list is from the join, five minutes ago. The network left is in it, and the scan is real.
static void testQuietLeave()
{
  Tablet &t = *fresh("a leave with no scan running");
  t.until(kMenu);
  const unsigned before = firmware.started;
  t.leave();
  CHECK(t.read() == std::vector<std::string>{"home"});   // the others were not heard for five minutes
  t.until(clockMs + 300);
  const auto got = t.scan();
  CHECK(firmware.started > before && got.names.size() == 4);
}

// One lost beacon in the first scan after the leave does not take the network away; an access point that is gone goes.
static void testLeftNetworkAges()
{
  Tablet &t = *fresh("the network left ages like any other");
  t.until(kMenu);
  t.leave();
  t.until(clockMs + 300);
  air[0].deaf = true;
  CHECK(t.scan().has("home"));
  t.until(clockMs + 9000);
  CHECK(!t.scan().has("home"));
  air[0].deaf = false;
  t.until(clockMs + 9000);
  CHECK(t.scan().has("home"));
}

// The access point goes away in the middle of a scan: the waiting scan ends, the next one is real, and the lost network, looked
// for and not heard, is gone from the list.
static void testLoss()
{
  Tablet &t = *fresh("the access point goes away during a scan");
  t.until(kMenu);
  t.send();
  t.until(kMenu + 490);
  air[0].on = false;
  t.lost();
  CHECK(t.wait(kMenu).ms < 1000);
  t.until(clockMs + 300);
  const unsigned before = firmware.started;
  const auto got = t.scan();
  CHECK(firmware.started > before && got.names.size() == 3 && !got.has("home"));
}

// Unchanged: a scan that ran to its end answers the asks of the next 8 s at once.
static void testCooldown()
{
  Tablet &t = *fresh("the cooldown after a whole scan");
  t.until(kMenu);
  t.leave();
  t.until(clockMs + 300);
  CHECK(t.scan().names.size() == 4);
  const unsigned before = firmware.started;
  for (int i = 0; i < 20; ++i) {
    const auto got = t.scan();
    CHECK(got.ms <= 200 && got.names.size() == 4);
  }
  CHECK(firmware.started == before);
  t.until(clockMs + 8000);
  CHECK(t.scan().ms > 2000 && firmware.started > before);
}

// Unchanged: a radio that refuses its scans is asked once in 8 s, however often macOS asks.
static void testRefused()
{
  Tablet &t = *fresh("a radio that refuses");
  t.until(kMenu);
  t.leave();
  t.until(clockMs + 300);
  firmware.refuse = true;
  const unsigned before = firmware.started;
  const uint64_t from = clockMs;
  while (clockMs < from + 20000) t.scan();
  CHECK(firmware.started - before <= 3);
}

// Unchanged (W-020): a join that waits stops the scan; its asks are settled, and no scan follows into the handshake and DHCP.
static void testJoinCuts(bool leaveFirst)
{
  Tablet &t = *fresh(leaveFirst ? "airportd leaves and joins at once" : "a join stops the idle scan");
  t.until(kMenu);
  if (!leaveFirst) {
    t.leave();
    t.until(clockMs + 300);
  }
  t.send();
  t.until(clockMs + 400);
  CHECK(firmware.running);
  const unsigned before = firmware.started;
  const uint64_t from = clockMs;
  if (leaveFirst) t.leave();
  t.askJoin();
  t.until(from + 200);
  CHECK(t.scan().ms <= 200);
  t.until(from + 2000);
  CHECK(t.station && t.joins == 2);
  CHECK(t.scan().ms <= 200);
  t.until(from + 7000);
  CHECK(firmware.started == before);
}

// Wi-Fi switched off during the scan, and during the one that took its place: whoever waited is told at once, none starts.
static void testOff(bool second)
{
  Tablet &t = *fresh(second ? "Wi-Fi off during the second scan" : "Wi-Fi off during the scan");
  t.until(kMenu);
  t.send();
  t.until(kMenu + 490);
  if (second) {
    t.leave();
    t.until(clockMs + 500);
    CHECK(firmware.running);
  }
  const unsigned before = firmware.started;
  const uint64_t from = clockMs;
  const size_t seen = t.front.events.size();
  t.wifiOff();
  t.until(from + 300);
  CHECK(t.front.events.size() > seen && t.front.events.back() == apple::kEvScanDone);
  t.until(from + 9000);
  CHECK(firmware.started == before);
}

// Another network of the list, heard too long ago to be handed over: the click's scan asks for it by name and finds it; so does the
// one for a network that hides its name.
static void testOtherNetwork(const char *name)
{
  Tablet &t = *fresh("another network, while joined");
  t.until(kMenu);
  const auto got = t.scan(name);
  CHECK(got.has(name) && gBgScanRequest.ssidCount == 1);
}

// A leave during a scan for a name: its ask ends, and the next one is a real scan.
static void testLeaveDuringNames()
{
  Tablet &t = *fresh("a leave during a scan for a name");
  t.until(kMenu);
  t.send("secret");
  t.until(kMenu + 490);
  t.leave();
  CHECK(t.wait(kMenu).ms < 1000);
  CHECK(t.scan("secret").has("secret"));
  const auto got = t.scan("home");
  CHECK(got.has("home"));
}

static bool empty(uint64_t quiet, Tablet &t)
{
  const unsigned before = firmware.started;
  t.until(clockMs + quiet);
  return firmware.started == before;
}

// The menu opened after five quiet minutes, joined on 5 GHz. What the first answer holds the menu shows about a second later.
static void testFirstOpening()
{
  Tablet &t = *fresh("the first opening after quiet minutes, joined on 5 GHz");
  air.push_back({"tower", 5, 5500});   // a radar channel
  air.push_back({"late", 6, 5745});
  t.until(kMenu);
  firmware.away = firmware.longest = firmware.visits = 0;
  firmware.shortestHome = ~0ull;
  const auto m = t.menu();
  std::printf("  joined on 5 GHz:   2.4 GHz after %llu ms (%zu networks), 5 GHz after %llu ms (%zu)\n",
              (unsigned long long)m.first.ms, m.first.names.size(), (unsigned long long)m.second.ms, m.second.names.size());
  CHECK(m.first.ms <= 650 && m.first.has("cafe") && m.first.has("home"));
  CHECK(m.second.ms <= 3200 && m.second.has("office") && m.second.has("late") && m.second.has("cafe"));
  // the radar channels follow by themselves and are announced
  const size_t seen = t.front.events.size();
  t.until(kMenu + 9000);
  CHECK(std::count(t.front.events.begin() + long(seen), t.front.events.end(), uint32_t(apple::kEvScanCacheUpdated)) >= 1);
  CHECK(t.read().size() == 6);
  std::printf("  the access point's channel: away %llu ms in all, %llu ms at most, back for %llu ms at least; %u channels\n",
              (unsigned long long)firmware.away, (unsigned long long)firmware.longest, (unsigned long long)firmware.shortestHome,
              firmware.visits);
  // never worse for the link than the scan of everything: 25 channels of 110 ms, 200 ms between them
  CHECK(firmware.away <= 25 * 110 && firmware.longest <= 110 && firmware.shortestHome >= 200 && firmware.visits == 36);
  CHECK(!firmware.probesOnRadar);
  CHECK(empty(100000, t));   // nobody asks: nothing more goes on the air
}

static void testFirstOpeningElsewhere(bool joined)
{
  Tablet &t = *fresh(joined ? "the first opening, joined on 2.4 GHz" : "the first opening, not joined", joined ? 2462 : 5240);
  air.push_back({"tower", 5, 5500});
  t.until(kMenu);
  if (!joined) {
    t.leave();
    t.until(clockMs + 300);
    gBgScanNext = ~0ull;   // and the timer's scan of an idle radio is not due
    gBgScan = kBgScanOver;
    gBgScanFlight = {};
    firmware.running = false;
    t.until(clockMs + 30000);
  }
  const auto m = t.menu();
  std::printf("  %s 2.4 GHz after %llu ms (%zu networks), 5 GHz after %llu ms (%zu)\n", joined ? "joined on 2.4 GHz:" : "not joined:       ",
              (unsigned long long)m.first.ms, m.first.names.size(), (unsigned long long)m.second.ms, m.second.names.size());
  CHECK(m.first.ms <= (joined ? 900 : 650) && m.first.has("cafe"));
  CHECK(m.second.ms <= 4500 && m.second.has("office"));
  if (!joined) CHECK(m.second.has("tower") && m.second.names.size() == 5);   // whole at once
  CHECK(!firmware.probesOnRadar);
}

// The menu stays open: airportd asks again every six seconds. A network that is gone leaves the list when its own channels were
// visited twice without it; a visit of other channels says nothing about it.
static void testOpenMenu()
{
  Tablet &t = *fresh("the menu stays open");
  t.until(kMenu);
  CHECK(t.menu().second.names.size() == 4);
  air[1].on = false;   // 2.4 GHz
  const uint64_t from = clockMs;
  uint64_t gone = 0;
  for (int i = 0; i < 8; ++i) {
    t.until(clockMs + 6000);
    const auto m = t.menu();
    CHECK(m.second.has("office") && m.second.has("home"));
    if (!gone && !m.first.has("cafe")) gone = clockMs - from;
  }
  CHECK(gone && gone <= 40000);
  Tablet &o = *fresh("one band asked for, again and again");
  o.until(kMenu);
  CHECK(o.menu().second.has("office"));
  for (int i = 0; i < 8; ++i) {
    o.until(clockMs + 9000);
    o.scan(nullptr, Tablet::kBand24);
  }
  CHECK(o.read().size() == 4);
}

// Only what was asked for goes on the air; a band the radio does not have is answered at once.
static void testOnlyTheAsked()
{
  Tablet &t = *fresh("only the channels asked for");
  t.until(kMenu);
  const unsigned started = firmware.started;
  unsigned visits = firmware.visits;
  CHECK(t.scan(nullptr, Tablet::kSix).ms <= 200 && firmware.started == started);
  const auto one = t.scan(nullptr, Tablet::kOne);
  CHECK(one.ms <= 600 && firmware.visits == visits + 1 && firmware.started == started + 1);
  visits = firmware.visits;
  t.scan(nullptr, Tablet::kBand24);
  CHECK(firmware.visits == visits + 11);
  CHECK(empty(20000, t));
}

// An ask while the radar channels are still being visited: the list answers, whatever waits for it (a click on a network begins so).
static void testAskDuringRadar()
{
  Tablet &t = *fresh("an ask during the radar channels");
  t.until(kMenu);
  t.menu();
  t.until(clockMs + 500);
  CHECK(firmware.running && firmware.passive);
  const auto m = t.menu();
  CHECK(m.second.ms <= 400 && m.second.names.size() == 4);
}

// Unchanged (W-020): a join that comes between or during the parts ends them all; none falls into the handshake and DHCP.
static void testJoinEndsParts(uint64_t after)
{
  Tablet &t = *fresh("a join during the parts");
  t.until(kMenu);
  t.leave();
  t.until(clockMs + 9000);
  t.send();
  t.until(clockMs + after);
  const uint64_t from = clockMs;
  t.askJoin();
  t.until(from + 200);
  const unsigned before = firmware.started;
  CHECK(t.scan().ms <= 200);
  t.until(from + 2000);
  CHECK(t.station && t.joins == 2);
  t.until(from + 7500);
  CHECK(firmware.started == before);
}

// An ask that comes between the plan of a part and its command is not lost.
static void testAskBeforeSend()
{
  Tablet &t = *fresh("an ask just before the command goes out");
  t.until(kMenu);
  static uint64_t second;
  piano_wifi_scan_status status;
  piano_wifi_assoc_scan_status(&status);
  static uint64_t epoch;
  epoch = status.epoch;
#ifdef SCAN_PARTS
  piano_wifi_assoc_request_scan(epoch, scanChannelOfFreq(2437));
  static int turns;
  turns = 0;
  static void (*ask)() = [] {
    if (++turns < 2) meanwhile = ask;   // past the slot's first look at the tickets
    else second = piano_wifi_assoc_request_scan(epoch, scanChannelOfFreq(5180));
  };
  meanwhile = ask;
  const unsigned visits = firmware.visits;
  for (uint64_t from = clockMs; clockMs < from + 4000;) {
    t.until(clockMs + 5);
    piano_wifi_assoc_scan_status(&status);
    if (second && status.settled >= second) break;
  }
  CHECK(second && status.settled >= second && firmware.visits == visits + 2);
#else
  (void)second;
#endif
}

// A weak signal asks for a scan of everything; an ask of the menu in between does not take its place.
static void testArmedStays()
{
  Tablet &t = *fresh("a scan of everything that is still to come");
  t.until(kMenu);
  gBgScan = kBgScanArmed;   // the station may not scan by itself in this model: it stays armed
  t.menu();
  t.until(clockMs + 9000);
  CHECK(gBgScan == kBgScanArmed);
}

int main()
{
  testFirstOpening();
  testFirstOpeningElsewhere(false);
  testFirstOpeningElsewhere(true);
  testOpenMenu();
  testOnlyTheAsked();
  testAskDuringRadar();
  for (uint64_t after : {100, 515, 700, 960, 1500, 2500}) testJoinEndsParts(after);
  testAskBeforeSend();
  testArmedStays();
  testMenuLeaveJoin(false);
  testMenuLeaveJoin(true);
  for (uint64_t after : {25, 1400, 5000, 7000})
    for (bool named : {true, false}) testJoinAt(after, named);
  testQuietLeave();
  testLeftNetworkAges();
  testLoss();
  testCooldown();
  testRefused();
  testJoinCuts(false);
  testJoinCuts(true);
  testOff(false);
  testOff(true);
  testOtherNetwork("office");
  testOtherNetwork("secret");
  testLeaveDuringNames();
  std::printf(failures ? "scan_leave_host: %d check(s) failed\n" : "scan_leave_host: all passed\n", failures);
  return failures ? 1 : 0;
}
