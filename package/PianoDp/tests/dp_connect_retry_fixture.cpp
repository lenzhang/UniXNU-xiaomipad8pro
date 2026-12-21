// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpPort.h"
#include "DpObserve.h"
#include "DpSession.h"
#include "DpuDpScanout.h"
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

using namespace pianodp;
using namespace pianodpd;
using pianodpu::dp::Connection;

PianoUsbComboLease piano_usbc_combo_lease;

namespace {
unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::exit(1); } } while (0)

using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnBusy, kIOReturnNotReady };
struct IOLock { bool held = false; };
void IOLockLock(IOLock *lock) { CHECK(!lock->held); lock->held = true; }
void IOLockUnlock(IOLock *lock) { CHECK(lock->held); lock->held = false; }
void IOSimpleLockLock(IOLock *lock) { IOLockLock(lock); }
void IOSimpleLockUnlock(IOLock *lock) { IOLockUnlock(lock); }
struct IOService {
  static IOService *serviceMatching(const char *) { CHECK(false); return nullptr; }
  static IOService *copyMatchingService(IOService *) { CHECK(false); return nullptr; }
  void release() { CHECK(false); }
  // Modelled INTF_0 words for the observation call (the same 1080p values as the frame model).
  IOReturn callPlatformFunction(const char *name, bool, void *p1, void *p2, void *p3, void *p4)
  {
    CHECK(std::string_view(name) == pianodpd::kIntfWordsFunction && p1 && !p2 && !p3 && !p4);
    auto &request = *static_cast<DpIntfWordsRequest *>(p1);
    request.words = {};
    request.words.en = 1;
    request.words.status = 1;
    request.words.config = 0x60000000;
    request.words.config2 = 0x11;
    request.words.panelFormat = 0x213f;
    request.words.countEn = 3;
    request.words.hsync = 0x044c0016;
    request.words.vsyncPeriod = 0x0012e1fc;
    request.words.vsyncWidth = 0x0000157c;
    request.words.dispHctl = 0x044b008c;
    request.words.actHctl = 0x044b008c;
    request.words.dataHctl = 0x044b008c;
    request.words.actDataHctl = 0;
    request.words.dispVStart = 0x0000c1e8;
    request.words.dispVEnd = 0x0012e1fb;
    request.words.actVStart = 0x0000c1e8;
    request.words.actVEnd = 0x0012e287;
    request.words.polarity = 0;
    request.words.mux = 0x404;
    request.words.frameAtEnable = 2;
    return kIOReturnSuccess;
  }
};
struct Board {
  bool startStream(DpLink, uint32_t, const DpMsaTu &) { CHECK(false); return false; }
  bool stopStream() { CHECK(false); return false; }
  // Modelled source stream readback (the 1080p HBR2x2 values).
  bool readStreamSource(DpStreamSourceObs &out) const
  {
    out = {};
    out.pixBranch = 1;
    out.pixRcgCmd = 0;
    out.pixRcgCfg = 0x2201;
    out.pixRcgM = 0x000b;
    out.pixRcgN = 0xff42;
    out.pixRcgD = 0xff37;
    out.p0IntfConfig = 0x12;
    out.p0Bist = 0;
    out.p0TimingEn = 0;
    out.hwVersion = 0x10020000;
    out.mainlinkCtrl = 0x02000003;
    out.stateCtrl = 0x80;
    out.configCtrl = 0x4117;
    out.laneMap = 0xe4;
    out.mainlinkReady = 1;
    out.intrStatus2 = 1;
    out.mvid = 0x2333;
    out.nvid = 0x8000;
    out.msaTotal = 0x04650898;
    out.msaStart = 0x002900c0;
    out.msaSync = 0x0005002c;
    out.msaActive = 0x04380780;
    out.msaMisc = 0x20;
    out.tuSize = 0x3f;
    out.tuBoundary = 0x0036001b;
    out.tuModeration = 0x00320035;
    return true;
  }
};
Board dpBoard() { return {}; }

struct Aux {
  DpTrainingTicket ticket;
  bool ownsRoute = true, trainedLink = true, watchRoute = true;
  unsigned closes = 0, sinkReads = 0;
  uint64_t sessionGeneration = 0;
  uint64_t *clock = nullptr, sinkDelayMs = 0;
  DpAuxStatus sinkReadStatus = DpAuxStatus::Ack;
  bool (*drain)(void *) = nullptr;
  void *context = nullptr;

  void beforeClose(bool (*callback)(void *), void *p) { drain = callback; context = p; }
  bool active() const { return ownsRoute; }
  bool trained() const { return trainedLink; }
  bool restorePending() const { return false; }
  const char *restoreFailure() const { return nullptr; }
  bool routeLost(uint32_t &generation) const
  {
    generation = ticket.generation;
    return ownsRoute && watchRoute && !ticket.current();
  }
  bool close()
  {
    ++closes;
    CHECK(drain && drain(context));
    ownsRoute = trainedLink = false;
    sessionGeneration = 0;
    return true;
  }
  void forget() { CHECK(false); }
  bool sendVideo() { CHECK(false); return false; }
  bool quiesceVideo() { CHECK(false); return false; }
  void setSessionGeneration(uint64_t generation) { sessionGeneration = generation; }
  // Modelled state/video-ready bits and +1 s DPCD sample.
  DpVideoStateObs videoState() const
  {
    DpVideoStateObs v;
    v.attempted = v.ready = true;
    v.stateCtrl = 0x80;
    v.mainlinkReady = 1;
    v.intrStatus2 = 5;
    v.mainlinkCtrl = 0x02000003;
    v.configCtrl = 0x4117;
    return v;
  }
  uint8_t sinkRevision() const { return 0x14; }
  void readSinkStatus(DpSinkStatusObs &out)
  {
    ++sinkReads;
    if (sinkDelayMs) *clock += sinkDelayMs;
    out = {.aux = sinkReadStatus, .sinkStatusAux = DpAuxStatus::Ack, .bytes = {1, 0, 0x77, 0x07}};
  }
};

constexpr PortEvent plugged{.valid = true, .port = 0, .orientation = 0, .mux = kMuxDp4, .pin = 3, .dp = true, .hpd = true};
constexpr PortEvent unplugged{.valid = true};
constexpr DpExternalTiming wide{{4400, 3840, 88, 296, 176, true}, {2250, 2160, 10, 72, 8, true}, 594000000, 60u << 16};
static_assert(wide.horizontal.active > kTest1080p60.horizontal.active);

#include "DpConnectConstants.inc"
constexpr unsigned expectedRetries = 8;
constexpr uint64_t retryMs = 500;
} // namespace

namespace pianodpu::dp {
struct Source {
  void *context;
  bool (*current)(void *, uint64_t);
  bool (*configure)(void *, uint32_t, const DpMsaTu &);
  bool (*video)(void *);
  bool (*idle)(void *);
  bool (*unconfigure)(void *);
};
} // namespace pianodpu::dp

namespace {
using event_t = void *;
constexpr unsigned THREAD_UNINT = 0, kMillisecondScale = 1;

class PianoDp {
 public:
  IOService provider;
  IOLock streamLock, portLock;
  Aux aux;
  DpTrainingHpd hpd;
  struct Connector {
    IOLock &lock;
    unsigned invalidations = 0;
    void invalidateIfCurrent(uint32_t generation) { CHECK(lock.held && generation); ++invalidations; }
  } fConnector{portLock};
  IOLock *fStreamLock = &streamLock, *fLock = &portLock;
  IOService *fDpu = &provider;
  Aux *fAux = nullptr;
  Stream fStream = Stream::desktop;
  StreamSession fSession;
  DpTrainingTicket fTicket;
  SleepGate fSleep;
  DpExternalModes fModes;
  DpLink fLink{kDpHbr2Khz, 4};
  Sink fSink;
  bool fStreamOnline = false;
  uint32_t fFrame = 0;
  uint64_t fNextConnect = 0, fLastFrameMs = 0, fFrameReportDue = 0;
  uint64_t fStreamEnableMs = 0, fObserveDue = 0, fObserveGeneration = 0;
  uint32_t fFrameAtEnable = 0;
  bool fFrameAtEnableValid = false, fObservePending = false;
  unsigned fConnectTries = 0, fAppliedLevel = 3;
  uint32_t fResourceGeneration = 0;
  unsigned fResourceSleepEpoch = 0, fResourceFailures = 0;
  bool fHaveLast = false, fRefused = false, fTrainingAvailable = true;
  PortEvent fLastRoute{};
  DpTrainingTicket fLastTicket;
  uint64_t fRouteRetryDue = 0;
  unsigned fRouteRetries = 0;
  static constexpr unsigned kRouteRetryMs = 250;

  struct Attempt { uint64_t time, generation; uint16_t width; };
  std::vector<Attempt> attempts;
  std::deque<Result> responses;
  Result fallback = Result::resources;
  unsigned terminal = 0, exhaustionLogs = 0, modeRefusals = 0, disconnects = 0;
  uint64_t now = 1000, timer = 0, published = 0;
  bool rasterStalled = false;

  explicit PianoDp(size_t modes = 2)
  {
    aux.clock = &now;
    issueTicket();
    fModes.count = modes;
    for (size_t i = 0; i < modes; ++i) fModes.modes[i] = i ? kTest1080p60 : wide;
#include "DpWorkerSetup.inc"
  }

  void issueTicket()
  {
    CHECK(activeDpRoute(plugged));
    fTicket = {hpd, hpd.observe(plugged)};
    CHECK(fTicket.generation);
    fTicket.armSleep(fSleep);
    aux.ticket = fTicket;
    aux.ownsRoute = aux.trainedLink = true;
    fConnectTries = 0;
  }

  void start(bool runWorker = true)
  {
    IOLockLock(fStreamLock);
    CHECK(fSleep.beginWork());
    connectStream();
    IOLockUnlock(fStreamLock);
    if (runWorker) tick(now);
  }

  void tick(uint64_t at)
  {
    CHECK(at >= now);
    now = at;
    uint64_t restoreDue = 0, statusDue = 0, cancelDue = 0;
    unsigned restoreRetries = 0;
    const char *restoreLogged = nullptr;
    bool needSample = false;
#include "DpWorkerTick.inc"
    CHECK(!streamLock.held && !portLock.held);
  }

  uint64_t nowMs() const { return now; }
  void connectStream();
  bool serviceStream();
  bool drainStream();
  unsigned routeRetries(uint8_t) const { CHECK(false); return 0; }
  bool lastRouteCurrent() const { CHECK(false); return false; }
  bool waitingForWakeSample() const { return false; }
  bool trainLink(const PortEvent &, Aux &, const DpTrainingTicket &) { CHECK(false); return false; }
  void loseTicket() { CHECK(hpd.observe(unplugged) != fTicket.generation && !fTicket.current()); }

  void assert_wait_timeout(event_t event, unsigned, uint32_t ms, unsigned)
  {
    CHECK(event == this && !streamLock.held && ms);
    timer = now + ms;
  }
  void assert_wait(event_t event, unsigned) { CHECK(event == this && !streamLock.held); timer = 0; }

  void setProperty(const char *name, uint64_t value, unsigned)
  {
    if (std::string_view(name) == "piano-dp-stream-generation") published = value;
  }
  void removeProperty(const char *) {}
  std::vector<std::string> lines;
  void note(std::string_view format, ...)
  {
    char buffer[512];
    va_list ap;
    va_start(ap, format);
    std::vsnprintf(buffer, sizeof buffer, std::string(format).c_str(), ap);
    va_end(ap);
    lines.emplace_back(buffer);
    if (format.starts_with("DP stream refused:")) ++terminal;
    if (format.find("resource retry budget exhausted") != format.npos) ++exhaustionLogs;
    if (format.starts_with("D5:")) ++modeRefusals;
  }
  size_t logged(const std::string &needle) const
  {
    return size_t(std::count_if(lines.begin(), lines.end(), [&](const std::string &line) { return line == needle; }));
  }
  size_t loggedPrefix(const std::string &prefix) const
  {
    return size_t(std::count_if(lines.begin(), lines.end(), [&](const std::string &line) { return line.starts_with(prefix); }));
  }

  IOReturn scanout(Request &request, const void *connection = nullptr, const void *data = nullptr)
  {
    CHECK(streamLock.held && !portLock.held);
    switch (request.action) {
      case Action::connect: {
        const auto &c = *static_cast<const Connection *>(connection);
        const auto &source = *static_cast<const pianodpu::dp::Source *>(data);
        CHECK(fTicket.current() && aux.trained() && source.current(source.context, request.generation));
        attempts.push_back({now, request.generation, c.mode.horizontal.active});
        request.result = responses.empty() ? fallback : responses.front();
        if (!responses.empty()) responses.pop_front();
        break;
      }
      case Action::query: {
        CHECK(fStreamOnline && fSession.generation() == published);
        request.head.generation = published;
        // Modelled 1080p60 stream: frame counter 2 at enable, advancing 60 frames per second.
        const uint64_t elapsed = now >= fStreamEnableMs ? now - fStreamEnableMs : 0;
        request.head.frame = rasterStalled ? fFrame : uint32_t(2 + elapsed * 60 / 1000);
        break;
      }
      case Action::disconnect:
        CHECK(!fSession.current(request.generation));
        ++disconnects;
        request.result = Result::ok;
        break;
      default:
        CHECK(false);
    }
    return kIOReturnSuccess;
  }
};

#include "DpConnectMethods.inc"

void recovery()
{
  PianoDp dp;
  dp.responses = {Result::resources, Result::resources, Result::resources, Result::resources, Result::resources, Result::ok};
  dp.start();
  CHECK(dp.attempts.size() == 2 && dp.fNextConnect == 1500 && dp.timer == 1500 && !dp.fSleep.mayFreeze());
  CHECK(!dp.terminal && !dp.fSession.generation() && !dp.published);
  dp.tick(1499);
  CHECK(dp.attempts.size() == 2 && dp.timer == 1500);
  dp.tick(1500);
  CHECK(dp.attempts.size() == 4 && dp.fNextConnect == 2000 && dp.timer == 2000);
  dp.tick(1999);
  CHECK(dp.attempts.size() == 4);
  dp.tick(2000);
  CHECK(dp.attempts.size() == 6 && dp.fStreamOnline && dp.published && dp.fSession.current(dp.published));
  CHECK(!dp.fNextConnect && !dp.terminal && dp.timer == 2050 && !dp.disconnects && !dp.aux.closes);
  for (size_t i = 0; i < dp.attempts.size(); ++i) {
    CHECK(dp.attempts[i].generation == i + 1 && dp.attempts[i].time == 1000 + i / 2 * 500);
    CHECK(dp.attempts[i].width == (i % 2 ? 1920 : 3840));
  }
  dp.tick(2500);
  CHECK(dp.attempts.size() == 6 && dp.fStreamOnline && !dp.fNextConnect);
}

void exhaust(PianoDp &dp)
{
  const uint64_t first = dp.now;
  const size_t before = dp.attempts.size();
  const unsigned logs = dp.exhaustionLogs;
  dp.start();
  for (unsigned n = 1; n <= expectedRetries; ++n) {
    const auto due = first + n * retryMs;
    CHECK(dp.fNextConnect == due && dp.timer == due && !dp.fSleep.mayFreeze());
    dp.tick(due - 1);
    CHECK(dp.attempts.size() == before + 2 * n && dp.exhaustionLogs == logs);
    dp.tick(due);
    dp.tick(due);   // Waking twice at the same deadline still runs one pass.
    CHECK(dp.attempts.size() == before + 2 * (n + 1));
  }
  CHECK(!dp.fNextConnect && !dp.fSession.generation() && !dp.fStreamOnline && dp.exhaustionLogs == logs + 1);
  CHECK(!dp.modeRefusals && dp.terminal == dp.exhaustionLogs);
}

void exhaustion()
{
  PianoDp dp;
  exhaust(dp);
  const size_t count = dp.attempts.size();
  for (unsigned i = 0; i < 20; ++i) dp.tick(dp.now + retryMs);
  CHECK(dp.attempts.size() == count && dp.terminal == 1 && !dp.fNextConnect);
  // Explicit retraining on the same connector ticket can try once. It cannot
  // restart the timer or repeat the exhaustion log.
  dp.start();
  CHECK(dp.attempts.size() == count + 2 && dp.terminal == 1 && !dp.fNextConnect);
  dp.loseTicket();
  dp.tick(dp.now);
  CHECK(dp.attempts.size() == count + 2 && !dp.fNextConnect && dp.aux.closes == 1 && dp.fSleep.mayFreeze());
  CHECK(dp.fConnector.invalidations == 1 && dp.terminal == 1);
}

void mixed()
{
  PianoDp dp;
  for (unsigned n = 0; n <= expectedRetries; ++n) {
    dp.responses.push_back(Result::resources);
    dp.responses.push_back(Result::busy);
  }
  exhaust(dp);
  CHECK(dp.responses.empty());
}

void newTicket()
{
  for (bool sleep : {false, true}) {
    PianoDp dp;
    exhaust(dp);
    const auto generation = dp.fTicket.generation;
    if (sleep) {
      CHECK(dp.fSleep.suspend());
      IOLockLock(&dp.streamLock);
      CHECK(dp.aux.close());
      IOLockUnlock(&dp.streamLock);
      dp.tick(dp.now);
      CHECK(dp.fSleep.takeAck());
      dp.fSleep.resume();
    } else {
      dp.loseTicket();
      dp.tick(dp.now);
    }
    CHECK(!dp.fNextConnect && !dp.fTicket.current() && dp.fSleep.mayFreeze());
    dp.issueTicket();
    CHECK((dp.fTicket.generation == generation) == sleep);
    exhaust(dp);
    CHECK(dp.exhaustionLogs == 2);
  }
}

void invalidation()
{
  PianoDp dp;
  dp.start();
  CHECK(dp.fNextConnect == 1500);
  // Isolate the connectStream entry check with no route-loss callback yet.
  dp.aux.watchRoute = false;
  dp.loseTicket();
  dp.tick(1499);
  CHECK(dp.attempts.size() == 2 && dp.timer == 1500);
  dp.tick(1500);
  CHECK(dp.attempts.size() == 2 && !dp.fNextConnect && !dp.terminal);

  PianoDp sleeping;
  sleeping.start();
  CHECK(sleeping.fNextConnect == 1500 && !sleeping.fSleep.mayFreeze() && sleeping.fSleep.suspend());
  sleeping.tick(1500);
  CHECK(sleeping.attempts.size() == 2 && !sleeping.fTicket.current());
  IOLockLock(&sleeping.streamLock);
  CHECK(sleeping.aux.close()); // The sleep handler closes AUX under this lock.
  IOLockUnlock(&sleeping.streamLock);
  sleeping.tick(1500);
  CHECK(!sleeping.fNextConnect && sleeping.fSleep.mayFreeze() && sleeping.fSleep.takeAck());
  sleeping.fSleep.resume();
  sleeping.tick(2000);
  CHECK(sleeping.attempts.size() == 2 && !sleeping.fNextConnect);
}

void refusal()
{
  PianoDp dp(3);
  // 2560x1440 at 241.7 MHz: the exact refresh 60.000198... Hz is above framePixels * 60 (the analysis's
  // counterexample for the panel's three remaining admission conditions).
  constexpr uint32_t qhdPixels = 2720u * 1481u, uhdPixels = 4400u * 2250u;
  dp.fModes.modes[0] = {{2720, 2560, 32, 80, 48, true}, {1481, 1440, 5, 33, 3, false}, 241700000,
                        uint32_t(((uint64_t(241700000) << 16) + qhdPixels / 2) / qhdPixels)};
  dp.fModes.modes[1] = kTest1080p60;
  dp.fModes.modes[2] = {{4400, 3840, 88, 296, 176, true}, {2250, 2160, 10, 72, 8, true}, 297000000,
                        uint32_t(((uint64_t(297000000) << 16) + uhdPixels / 2) / uhdPixels)};
  dp.responses = {Result::mode, Result::ok};
  dp.start();
  CHECK(dp.attempts.size() == 2 && dp.attempts[0].width == 2560 && dp.attempts[1].width == 1920);
  CHECK(dp.logged("D5: 2560x1440@60 refused: the timing does not fit (wide bus, link cap, refresh) [t.pixelHz > framePixels * 60]") == 1);
  CHECK(dp.logged("D5 obs route 1 gen 2: 3840x2160@30 not tried: an earlier candidate (1920x1080) was accepted") == 1);
  CHECK(dp.fStreamOnline && dp.published == 2 && dp.fSession.generation() == 2);
}

void observe()
{
  PianoDp dp(2);
  dp.responses = {Result::ok};
  dp.start();
  CHECK(dp.fStreamOnline && dp.published == 1 && dp.fObservePending && dp.fFrameAtEnable == 2);
  const std::string base = "D5 obs route 1 gen 1";
  CHECK(dp.logged(base + " pixel0: branch 00000001 rcg cmd 00000000 cfg 00002201 (source 2 mode 2 hid 1) M 000b N ff42 D ff37") == 1);
  CHECK(dp.logged(base + " link: hw 10020000 mainlink_ctrl 02000003 state 00000080 config 00004117 (lanes 2) lane_map 000000e4 "
                         "mainlink_ready 00000001 intr_status2 00000001 mvid 00002333 nvid 00008000") == 1);
  CHECK(dp.logged(base + " msa: total 04650898 start 002900c0 sync 0005002c active 04380780 misc 00000020") == 1);
  CHECK(dp.logged(base + " tu/p0: tu_size 0000003f boundary 0036001b moderation 00320035; p0 intf_config 00000012 (wide_bus 1) "
                         "bist 00000000 timing_engine 00000000") == 1);
  CHECK(dp.logged(base + " send_video: ready state_ctrl 00000080 mainlink_ready 00000001 intr_status2 00000005 "
                         "mainlink_ctrl 02000003 config 00004117") == 1);
  CHECK(dp.logged(base + " intf0 timing: hsync 044c0016 vsync_period 0012e1fc vsync_width 0000157c disp_hctl 044b008c "
                         "act_hctl 044b008c data_hctl 044b008c act_data_hctl 00000000 vstart 0000c1e8 vend 0012e1fb "
                         "active_vstart 0000c1e8 active_vend 0012e287 polarity 00000000 border 00000000 underflow_color 00000000 "
                         "hsync_skew 00000000") == 1);
  CHECK(dp.logged(base + " intf0 config: en 00000001 status 00000001 config 60000000 config2 00000011 panel_format 0000213f "
                         "count_en 00000003 mux 00000404 frame_at_enable 00000002") == 1);
  CHECK(dp.logged("D5 obs route 1 gen 1: 1920x1080@60 not tried: an earlier candidate (3840x2160) was accepted") == 1);
  CHECK(dp.loggedPrefix(base + " +1s:") == 0 && dp.aux.sinkReads == 0);
  dp.tick(1999);
  CHECK(dp.loggedPrefix(base + " +1s:") == 0 && dp.aux.sinkReads == 0);
  dp.tick(2000);
  CHECK(dp.logged(base + " +1s: dt 1000 ms INTF_0 frame 2 at enable, 62 now, advanced 60 (~60 frames/s)") == 1);
  CHECK(dp.logged("D3 obs route 1 gen 1 DPCD 0x200-0x203 +1s after stream start: raw 01007707; sink_count 1; service_vector "
                  "0x00; lane_status 0x77 0x07 (lane0 0x7 lane1 0x7 lane2 0x7 lane3 0x0); "
                  "0x204 unsampled (clear-on-read); 0x205 0x00") == 1);
  CHECK(dp.aux.sinkReads == 1);
  dp.tick(3000);
  CHECK(dp.loggedPrefix(base + " +1s:") == 1 && dp.aux.sinkReads == 1);
  // A new connection generation logs its own readings once, and the previous generation's remain single.
  dp.loseTicket();
  dp.tick(3000);
  CHECK(!dp.fObservePending && !dp.fSession.generation() && !dp.fStreamOnline);
  dp.issueTicket();
  const uint64_t nextRoute = dp.fTicket.generation;
  CHECK(nextRoute > 1);
  dp.responses = {Result::ok};
  dp.start();
  const std::string second = "D5 obs route " + std::to_string(nextRoute) + " gen 2";
  CHECK(dp.loggedPrefix(second + " pixel0:") == 1 && dp.loggedPrefix(second + " intf0 timing:") == 1 &&
        dp.loggedPrefix(second + " intf0 config:") == 1);
  CHECK(dp.loggedPrefix(base + " pixel0:") == 1);
  CHECK(dp.loggedPrefix(second + " +1s:") == 0 && dp.aux.sinkReads == 1);
  dp.tick(4000);
  CHECK(dp.logged(second + " +1s: dt 1000 ms INTF_0 frame 2 at enable, 62 now, advanced 60 (~60 frames/s)") == 1);
  CHECK(dp.aux.sinkReads == 2);
  CHECK(dp.loggedPrefix(base + " +1s:") == 1 && dp.loggedPrefix(second + " +1s:") == 1);
  dp.tick(5000);
  CHECK(dp.aux.sinkReads == 2);
}

void observeTimeout()
{
  for (const uint64_t delay : {249u, 250u, 251u, 1006u}) {
    PianoDp dp;
    dp.responses = {Result::ok};
    dp.start();
    dp.aux.sinkDelayMs = delay;
    dp.aux.sinkReadStatus = DpAuxStatus::Timeout;
    dp.tick(2000);
    CHECK(dp.now == 2000 + delay && dp.fFrame == 62 && dp.fLastFrameMs == 2000);
    CHECK(dp.aux.sinkReads == 1 && dp.fStreamOnline && dp.published == 1);
    CHECK(!dp.fConnector.invalidations && !dp.disconnects && !dp.aux.closes);
    CHECK(dp.loggedPrefix("D3 obs route 1 gen 1 DPCD 0x200-0x203 +1s after stream start: read failed (aux Timeout)") == 1);
    dp.tick(dp.now);
    CHECK(dp.fFrame > 62 && dp.fStreamOnline && dp.aux.sinkReads == 1);
  }

  // A genuine stall at the sample still takes the existing teardown path.
  PianoDp dp;
  dp.responses = {Result::ok};
  dp.start();
  dp.tick(1750);
  dp.rasterStalled = true;
  dp.aux.sinkDelayMs = 1006;
  dp.aux.sinkReadStatus = DpAuxStatus::Timeout;
  dp.tick(2000);
  CHECK(dp.aux.sinkReads == 1 && !dp.fStreamOnline && !dp.published);
  CHECK(dp.fConnector.invalidations == 1 && dp.disconnects == 1 && dp.aux.closes == 1);
}

void terminal()
{
  for (Result result : {Result::ok, Result::stale, Result::mode, Result::budget, Result::backend, Result::held, Result::offline}) {
    PianoDp dp(6);
    dp.fallback = result;
    dp.start(result != Result::held);
    const bool online = result == Result::ok;
    const size_t count = online || result == Result::held || result == Result::stale ? 1 :
                         result == Result::backend ? 4 : dp.fModes.count;
    CHECK(dp.attempts.size() == count && dp.fStreamOnline == online && !dp.fNextConnect);
    CHECK(dp.fConnectTries == count && dp.terminal == unsigned(!online));
    CHECK(bool(dp.fSession.generation()) == (online || result == Result::held));
    if (result == Result::held) {
      CHECK(!dp.fSession.current(dp.fSession.generation()) && !dp.published);
      dp.tick(2000);
      CHECK(dp.disconnects == 1 && !dp.fSession.generation());
    } else {
      dp.tick(2000);
    }
    CHECK(dp.attempts.size() == count && !dp.fNextConnect);
  }
  PianoDp narrower;
  narrower.responses = {Result::resources, Result::ok};
  narrower.start();
  CHECK(narrower.attempts.size() == 2 && narrower.attempts[0].time == narrower.attempts[1].time);
  CHECK(narrower.fStreamOnline && !narrower.fNextConnect && !narrower.terminal);

  PianoDp busy;
  busy.fallback = Result::busy;
  busy.start();
  CHECK(busy.attempts.size() == 1 && busy.fConnectTries == 0 && busy.fNextConnect == 1500);
  busy.tick(1499);
  CHECK(busy.attempts.size() == 1);
  busy.tick(1500);
  CHECK(busy.attempts.size() == 2 && busy.fConnectTries == 0 && busy.fNextConnect == 2000);
}
} // namespace

int main(int argc, char **argv)
{
  CHECK(argc == 2);
  const std::string_view scenario = argv[1];
  std::fprintf(stderr, "PianoDp connect retry: %s\n", argv[1]);
  if (scenario == "recovery") recovery();
  else if (scenario == "exhaustion") exhaustion();
  else if (scenario == "mixed") mixed();
  else if (scenario == "invalidation") invalidation();
  else if (scenario == "new-ticket") newTicket();
  else if (scenario == "refusal") refusal();
  else if (scenario == "observe") observe();
  else if (scenario == "observe-timeout") observeTimeout();
  else if (scenario == "terminal") terminal();
  else CHECK(false);
  std::printf("PianoDp %s: %u checks passed\n", argv[1], checks);
}
