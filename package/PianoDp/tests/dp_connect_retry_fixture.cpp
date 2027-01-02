// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpAuxEngine.h"
#include "DpConnector.h"
#include "DpObserve.h"
#include "DpSession.h"
#include "DpSound.h"
#include "DpWay.h"
#include "gpl-2.0-only/DpTransport.h"
#include "DpuDpSession.h"
#include "PianoAdspContract.h"
#include "PianoDpuFlipClient.h"
#include "PianoUsbcArbiter.h"
#include "PianoUsbcPort.h"
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

using namespace pianodp;
using namespace pianodpd;
using pianodpu::dp::Connection;

namespace {
unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::exit(1); } } while (0)

struct { unsigned train = 1, survey = 0; bool hwGatedAhb = true; } gArgs;
uint64_t clockMs = 1000;
uint64_t nowMs() { return clockMs; }
bool portStale;
unsigned portKicks;
} // namespace

extern "C" bool piano_port_stale() { return portStale; }
extern "C" void piano_port_kick() { ++portKicks; }
extern "C" void piano_adsp_health(PianoAdspHealth *) { CHECK(false); }
extern "C" uint32_t piano_port_seen(void) { return 0; }

namespace {
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnBusy, kIOReturnNotReady, kIOReturnOffline, kIOReturnBadArgument,
       kIOReturnIOError, kIOReturnAborted };
struct IOLock { bool held = false; };
void (*lockHolder)(IOLock *);   // who has the lock and lets go of it, once
void IOLockLock(IOLock *lock)
{
  if (auto *holder = lockHolder; holder && lock->held) {
    lockHolder = nullptr;
    holder(lock);
  }
  CHECK(!lock->held);
  lock->held = true;
}
[[maybe_unused]] bool IOLockTryLock(IOLock *lock) { return !lock->held && (lock->held = true); }
void IOLockUnlock(IOLock *lock) { CHECK(lock->held); lock->held = false; }
void IOSimpleLockLock(IOLock *lock) { IOLockLock(lock); }
void IOSimpleLockUnlock(IOLock *lock) { IOLockUnlock(lock); }
struct IOService {
  bool inactive = false;
  bool isInactive() const { return inactive; }
  IOService *getClient() { return inactive ? nullptr : this; }
  IOService *getProvider() { return inactive ? nullptr : this; }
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
  bool startStream(const StreamPlan &) { CHECK(false); return false; }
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

struct DpAuxEngine {
  DpTrainingTicket ticket;
  bool ownsRoute = true, trainedLink = true, closing = false, attempted = true;
  unsigned closes = 0, routeAttempts = 0, trainings = 0, sinkReads = 0;
  unsigned routeErrors = 0;       // the port's PHY does not come up this many times
  bool staleInTraining = false;   // the port changes while the link trains
  unsigned irqReads = 0, irqReadFailures = 0;
  bool irqPending = false;
  bool uhd = false;       // the sink also has 3840x2160 at 30 Hz, its first timing
  uint64_t sessionGeneration = 0;
  uint64_t *clock = nullptr, sinkDelayMs = 0;
  bool mayHold = false;   // the drain may refuse: the display's sound is not known to have ended
  DpAuxStatus sinkReadStatus = DpAuxStatus::Ack;
  bool (*drain)(void *) = nullptr;
  void *context = nullptr;

  void beforeClose(bool (*callback)(void *), void *p) { drain = callback; context = p; }
  void preferTiming(const DpExternalTiming &, bool = true) {}
  bool retrainFor(const DpExternalTiming &, const pianodpu::external::DscConfig &, DpLink &link, DpTrainResult * = nullptr)
  {
    link = {kDpHbr2Khz, 2};
    return true;
  }
  bool disableCompression() { return true; }
  bool active() const { return ownsRoute; }
  bool trained() const { return trainedLink; }
  bool restorePending() const { return closing; }
  bool irqRetryPending() const { return irqPending && trainedLink && !closing && ticket.current(); }
  const char *restoreFailure() const { return nullptr; }
  bool close()
  {
    if (!ownsRoute) return true;
    ++closes;
    const bool drained = drain && drain(context);
    CHECK(drained || mayHold);
    closing = !drained;
    if (!drained) return false;
    ownsRoute = trainedLink = irqPending = false;
    sessionGeneration = 0;
    return true;
  }
  void forget() { if (!ownsRoute) attempted = false; }
  void setStage(unsigned) {}
  const char *routeFailure() const { return "host fixture PHY"; }
  DpDiscoveryStatus trainingEvent(unsigned, const PortEvent &route, const DpTrainingTicket &request, DpDiscovery &result, uint64_t)
  {
    result = {};
    if (!request.current()) return DpDiscoveryStatus::Ignored;
    if (!activeDpRoute(route)) {
      const bool had = active();
      result.restorePending = !close();
      return result.restorePending ? DpDiscoveryStatus::RouteError : had ? DpDiscoveryStatus::Disconnected : DpDiscoveryStatus::Ignored;
    }
    const bool repeat = attempted && ticket.generation == request.generation;
    if (repeat && trainedLink) {
      if (!route.irq) return DpDiscoveryStatus::Ignored;
      ++irqReads;
      irqPending = irqReadFailures != 0;
      if (irqPending) --irqReadFailures;
      return DpDiscoveryStatus::Ignored;
    }
    if (repeat && !route.irq) return DpDiscoveryStatus::Ignored;
    if (!close()) {
      result.restorePending = true;
      return DpDiscoveryStatus::RouteError;
    }
    ++routeAttempts;
    attempted = true;
    ticket = request.route();
    if (routeErrors) {
      --routeErrors;
      return DpDiscoveryStatus::RouteError;
    }
    ownsRoute = true;
    if (staleInTraining) {   // the engine leaves the PHY to its owner's next step
      portStale = true;
      return DpDiscoveryStatus::Ignored;
    }
    trainedLink = true;
    ++trainings;
    result.training.link = {kDpHbr2Khz, 2};
    result.edid.modeCount = 1;
    result.edid.modes[0].timing = {148500, 1920, 280, 88, 44, 1080, 45, 4, 5, true, true};
    if (uhd) {
      result.edid.modes[1] = result.edid.modes[0];
      result.edid.modes[0].timing = {297000, 3840, 560, 176, 88, 2160, 90, 8, 10, true, true};
      result.edid.modeCount = 2;
    }
    return DpDiscoveryStatus::Trained;
  }
  bool sendVideo(bool = false) { CHECK(false); return false; }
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
    CHECK(trained() && ticket.current() && sessionGeneration);
    ++sinkReads;
    if (sinkDelayMs) *clock += sinkDelayMs;
    out = {.aux = sinkReadStatus, .sinkStatusAux = DpAuxStatus::Ack, .bytes = {1, 0, 0x77, 0x07}};
  }
};

constexpr DpExternalTiming wide{{4400, 3840, 88, 296, 176, true}, {2250, 2160, 10, 72, 8, true}, 594000000, 60u << 16};
static_assert(wide.horizontal.active > kTest1080p60.horizontal.active);

#include "DpConnectConstants.inc"
constexpr uint64_t retryMs = 500;
// PianoAudio's side of the display's sound: its graph is closed some polls after the offer goes.
struct SoundClient {
  bool open = false, answers = true;
  unsigned closeAfter = 5, changes = 0, polls = 0;
  void (*step)(void *) = nullptr;
  void *context = nullptr;
};
struct SoundEnv {
  SoundClient *client = nullptr;
  bool held = false;
  void lock() { CHECK(!held); held = true; }
  void unlock() { CHECK(held); held = false; }
  void sleep(unsigned) { CHECK(!held && client); client->step(client->context); }
};
struct SoundLink {
  DpLink link{};
  bool on = false;
  unsigned ons = 0;
  bool soundOn() { CHECK(link.lanes); ++ons; return on = true; }
  bool soundOff() { on = false; return true; }
};
using event_t = void *;
using wait_result_t = int;
constexpr unsigned THREAD_UNINT = 0, kMillisecondScale = 1, THREAD_AWAKENED = 0;
constexpr void *THREAD_CONTINUE_NULL = nullptr;
int current_thread() { return 0; }
unsigned slept;
void stage(int, const char *) { CHECK(false); }
void IOSleep(unsigned ms) { slept += ms; clockMs += ms; }

class PianoDp {
 public:
  IOService provider;
  IOLock streamLock, portLock;
  DpAuxEngine aux;
  DpConnector fConnector;
  DpWay fWay;
  uint32_t fTurn = 0;
  template <class F> void way(F f)
  {
    IOSimpleLockLock(fLock);
    f(fWay, fTurn, nowMs());
    IOSimpleLockUnlock(fLock);
  }
  void wayNews();
  IOLock *fStreamLock = &streamLock, *fLock = &portLock;
  IOService *fDpu = &provider;
  DpAuxEngine *fAux = nullptr;
  static constexpr unsigned kRing = 16;
  PianoPortEvent fRing[kRing];
  unsigned fHead = 0, fCount = 0, fDropped = 0, fDroppedLogged = 0, events = 0;
  Stream fStream = Stream::desktop;
  StreamSession fSession;
  DpTrainingTicket fTicket;
  DpExternalModes fModes;
  StreamPlan fPlans[DpExternalModes::kMaxModes]{};
  StreamPlan fSelected{};
  sm8750dp::DpDscSinkCaps fDscSink{};
  HeadMode fPublishedModes[kMaxExternalTimingModes]{};
  HeadModes fHeadModes;
  uint32_t fCurrentTimingId = 0, fPreferredTimingId = 0, fChosenTimingId = 0;
  bool fDisplayOn = true, fAnnounced = false;
  DpLink fLink{kDpHbr2Khz, 4};
  Sink fSink;
  SoundClient sound;
  SoundEnv fSoundEnv{&sound};
  SoundLink fSoundLink;
  DpSoundPort<SoundEnv, SoundLink> fSound{fSoundEnv};
  bool fSoundUsable = false;
  bool fStreamOnline = false;
  uint32_t fFrame = 0;
  uint64_t fNextConnect = 0, fLastFrameMs = 0, fFrameReportDue = 0;
  uint64_t fStreamEnableMs = 0, fObserveDue = 0, fObserveGeneration = 0;
  uint32_t fFrameAtEnable = 0;
  bool fFrameAtEnableValid = false, fObservePending = false;
  unsigned fConnectTries = 0;
#include "DpWorkerState.inc"
  const char *fLevelWhy = "fixture";
  bool fPassWanted = false, fResurveyed = false, fResurvey = false;
  uint32_t fEvents = 0;
  bool fTrainingAvailable = true;
  PianoPortDisplay fPort{}, fSeenPort{}, fRoutePort{};
  DpDiscovery fDiscovery;
  PianoPortDisplay port{.awake = true};
  unsigned level = 3;

  struct Attempt { uint64_t time, generation; uint16_t width; };
  struct Published { uint32_t timingId = 0, count = 0, nativeIndex = 0; uint16_t nativeWidth = 0, nativeHeight = 0; std::vector<uint32_t> clocks, ids; };
  std::vector<Attempt> attempts;
  Published publishedModes;
  std::deque<Result> responses;
  Result fallback = Result::busy;
  size_t goneAt = 0;
  unsigned busyDisconnects = 0;
  unsigned terminal = 0, modeRefusals = 0, disconnects = 0, withdrawals = 0;
  Head shown;   // what the DPU announces
  uint64_t now = 1000, timer = 0, published = 0;
  bool rasterStalled = false, disconnectBusy = false, switching = false;

  explicit PianoDp(size_t modes = 2, bool linked = true)
  {
    aux.clock = &now;
    portKicks = slept = 0;
    if (linked) issueTicket();
    else {
      aux.ownsRoute = aux.trainedLink = aux.attempted = false;
      fAppliedLevel = liveLevel();
      fAppliedKey = policyKey(fAppliedLevel);
      fallback = Result::ok;
      clockMs = now;
    }
    fModes.count = modes;
    for (size_t i = 0; i < modes; ++i) {
      fModes.modes[i] = i ? kTest1080p60 : wide;
      fModes.timingIds[i] = 2049 + uint32_t(i) * 31;
    }
#include "DpWorkerSetup.inc"
  }

  // A display is there and its link trained, as the passes of the port's owner leave it.
  void issueTicket()
  {
    port = {4, 0, true, true, port.plugs + 1, port.irqs};
    fPort = fSeenPort = fRoutePort = port;
    fConnector.pass(port);
    PortEvent event;
    DpTrainingTicket ticket;
    CHECK(fConnector.take(event, ticket) && activeDpRoute(event) && ticket.generation);
    aux.ticket = fTicket = ticket.route();
    aux.ownsRoute = aux.trainedLink = aux.attempted = true;
    fRoute = true;
    fRouteGeneration = ticket.generation;
    fAppliedLevel = liveLevel();
    fAppliedKey = policyKey(fAppliedLevel);
    fConnectTries = 0;
  }

  void start(bool runWorker = true)
  {
    clockMs = now;
    IOLockLock(fStreamLock);
    connectStream();
    IOLockUnlock(fStreamLock);
    if (runWorker) tick(now);
  }

  void tick(uint64_t at)
  {
    CHECK(at >= now);
    now = clockMs = at;
    worker = this;
    uint64_t statusDue = 0;
    bool surveyed = true;
#include "DpWorkerTick.inc"
    (void)onAtStart;   // read once more before the worker blocks, which this does not
    if (clockMs > now) now = clockMs;
    CHECK(!streamLock.held && !portLock.held);
  }

  // The port owner's side: its thread is in the pass until the worker is done with it.
  void pass()
  {
    portStale = false;
    worker = this;
    portPass(this, &port);
    CHECK(!fPassWanted && !streamLock.held && !portLock.held);
  }
  void plug() { port.lanes = 4; port.hpd = true; ++port.plugs; pass(); }
  void unplug() { port.lanes = 0; port.hpd = false; pass(); }
  void sleep() { port.awake = false; pass(); }
  void wake() { port.awake = true; pass(); }

  void connectStream();
  bool serviceStream();
  bool drainStream(bool switchingMode = false);
  Result connectMode(const Connection &, Request &);
  void streamConnected(const Connection &);
  IOReturn switchStreamMode(Request &);
  IOReturn chooseMode(Request &request)
  {
    struct Switching {
      bool &on;
      explicit Switching(bool &flag) : on(flag) { on = true; }
      ~Switching() { on = false; }
    } mark(switching);
    auto *r = &request;
#include "DpSetMode.inc"
  }
  static void portPass(void *, const PianoPortDisplay *);
  bool closeRoute(DpAuxEngine &);
  void passRoute(DpAuxEngine &);
  bool routeDue(const DpAuxEngine &);
  uint32_t policyKey(unsigned wanted) const { return wanted | uint32_t(fLanes) << 4; }
  void reportPlan(const DpAuxEngine &, unsigned) {}
  void runSurvey(bool) { CHECK(false); }
  void handle(const PianoPortEvent &) { ++events; }
  bool displayOn() const { return fDisplayOn; }
  bool sinkHere();
  void withdrawDisplay();
  unsigned liveLevel() const { return displayOn() ? level : 0; }
  void trainLink(const PortEvent &, DpAuxEngine &, const DpTrainingTicket &);
  // Two threads share one here: the owner's waits in portPass while the worker's does its round.
  static inline PianoDp *worker = nullptr;
  static inline event_t waiting = nullptr;
  static void thread_wakeup(event_t) {}
  static void assert_wait_timeout(event_t event, unsigned, uint32_t ms, unsigned)
  {
    CHECK(event == worker && !worker->streamLock.held && ms);
    worker->timer = clockMs + ms;
  }
  static void assert_wait(event_t event, unsigned)
  {
    CHECK(!worker->streamLock.held);
    waiting = event;
    if (event == worker) worker->timer = 0;
  }
  static void clear_wait(int, unsigned) {}
  static void thread_block(void *)
  {
    if (waiting != &worker->fPassWanted) return;
    waiting = nullptr;
    worker->tick(worker->now);
  }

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
        if (attempts.size() == goneAt) {
          port.lanes = 0;
          port.hpd = false;
          portStale = true;   // the port's owner knows already; its pass comes when this one is over
          fConnector.pass(port);
        }
        publishedModes.timingId = c.timingId;
        publishedModes.count = c.headModes.count;
        publishedModes.nativeIndex = c.headModes.nativeIndex;
        publishedModes.nativeWidth = c.headModes.nativeWidth;
        publishedModes.nativeHeight = c.headModes.nativeHeight;
        publishedModes.clocks.clear();
        publishedModes.ids.clear();
        for (uint32_t i = 0; i < c.headModes.count; ++i) {
          publishedModes.clocks.push_back(c.headModes.list[i].timing.pixelHz);
          publishedModes.ids.push_back(c.headModes.list[i].id);
        }
        request.result = responses.empty() ? fallback : responses.front();
        if (!responses.empty()) responses.pop_front();
        if (request.result == Result::ok) shown = request.head = {request.generation, c.sink, c.mode, c.timingId, 2};
        break;
      }
      case Action::query: {
        CHECK(fStreamOnline && fSession.generation() == published);
        request.head = shown;
        // Modelled 1080p60 stream: frame counter 2 at enable, advancing 60 frames per second.
        const uint64_t elapsed = now >= fStreamEnableMs ? now - fStreamEnableMs : 0;
        request.head.frame = rasterStalled ? fFrame : uint32_t(2 + elapsed * 60 / 1000);
        break;
      }
      case Action::disconnect:
        CHECK(switching || !fSession.current(request.generation));
        CHECK(!fSoundLink.on && !sound.open);   // nothing feeds the stream that stops here
        if (disconnectBusy) return kIOReturnBusy;
        if (busyDisconnects) {
          --busyDisconnects;
          return kIOReturnBusy;
        }
        ++disconnects;
        shown.dark = true;
        request.result = Result::ok;
        break;
      case Action::withdraw:
        request.result = fSession.generation() ? Result::busy : Result::ok;
        if (request.result != Result::ok) break;
        CHECK(!fSoundLink.on);
        ++withdrawals;
        shown = {};
        break;
      default:
        CHECK(false);
    }
    return kIOReturnSuccess;
  }
};

#include "DpConnectMethods.inc"

void sound()
{
  PianoDp dp;
  dp.fallback = Result::ok;
  dp.fSoundUsable = true;
  uint64_t claimed = 0;
  struct Context { PianoDp &dp; uint64_t &claimed; } context{dp, claimed};
  dp.sound.context = &context;
  // The client closes its graph once the offer is gone, then lets the link go.
  dp.sound.step = [](void *p) {
    auto &c = *static_cast<Context *>(p);
    if (!c.claimed || c.dp.fSound.offer().generation == c.claimed || !c.dp.sound.answers || ++c.dp.sound.polls < c.dp.sound.closeAfter) return;
    c.dp.sound.open = false;
    if (c.dp.fSound.run(c.claimed, false) != DpSoundDone) return;
    c.dp.fSound.release(c.claimed);
    c.claimed = 0;
  };
  DpSoundClient client;
  client.context = &dp.sound;
  client.changed = [](void *p) { ++static_cast<SoundClient *>(p)->changes; };
  dp.fSound.attach(client);
  const auto play = [&] {
    const auto offer = dp.fSound.offer();
    CHECK(offer.generation && offer.generation == dp.published && dp.fSound.claim(offer.generation));
    claimed = offer.generation;
    dp.sound.polls = 0;
    CHECK(dp.fSound.run(claimed, true) == DpSoundPending);
    dp.tick(dp.now + 50);
    CHECK(dp.fSound.run(claimed, true) == DpSoundDone && dp.fSoundLink.on);
    dp.sound.open = true;
  };
  dp.start();
  play();
  const auto first = dp.published;

  // A mode change waits for the graph. A busy DPU or a graph that does not close leaves picture and sound as they were.
  Request request{.action = Action::setMode, .generation = first, .timingId = dp.fModes.timingIds[1]};
  dp.disconnectBusy = true;
  CHECK(dp.chooseMode(request) == kIOReturnBusy && dp.published == first && dp.fStreamOnline && !dp.disconnects);
  CHECK(dp.fSound.offer().generation == first && !dp.fSoundLink.on && !claimed);
  dp.disconnectBusy = false;
  play();
  dp.sound.answers = false;
  request = {.action = Action::setMode, .generation = first, .timingId = dp.fModes.timingIds[1]};
  CHECK(dp.chooseMode(request) == kIOReturnBusy && dp.published == first && dp.fStreamOnline && !dp.disconnects && dp.sound.open);
  CHECK(dp.fSound.offer().generation == first);
  dp.sound.answers = true;
  dp.sound.polls = 0;
  request = {.action = Action::setMode, .generation = first, .timingId = dp.fModes.timingIds[1]};
  CHECK(dp.chooseMode(request) == kIOReturnSuccess && dp.published > first && dp.disconnects == 1 && !claimed);
  play();

  // The plug goes while the DSP does not answer: the stream and its link stay until it did.
  const unsigned before = dp.disconnects;
  dp.sound.answers = false;
  dp.aux.mayHold = true;
  dp.unplug();
  dp.tick(dp.now + 50);
  CHECK(!portKicks);
  dp.tick(dp.now + 50);
  CHECK(portKicks == 1);   // the owner is asked for another pass
  dp.pass();
  CHECK(dp.disconnects == before && dp.aux.active() && dp.sound.open && dp.fSoundLink.on && dp.fSession.generation() == claimed);
  CHECK(!dp.fStreamOnline && !dp.fSound.offer().generation);
  dp.sound.answers = true;
  dp.aux.mayHold = false;
  dp.pass();
  CHECK(dp.disconnects == before + 1 && !dp.aux.active() && !dp.fSession.generation() && !claimed && !dp.fSoundLink.on);

  // A sink without sound is not offered.
  dp.issueTicket();
  dp.fSoundUsable = false;
  dp.start();
  CHECK(dp.fStreamOnline && !dp.fSound.offer().generation);
}

// A busy DPU: its translation is not up yet, or the head before has not gone. Every retry takes one mode, for as long as it is busy.
void recovery()
{
  PianoDp dp;
  dp.responses = {Result::busy, Result::busy, Result::ok};
  dp.start();
  CHECK(dp.attempts.size() == 1 && dp.fNextConnect == 1500 && dp.timer == 1500);
  CHECK(!dp.terminal && !dp.fSession.generation() && !dp.published);
  dp.tick(1499);
  CHECK(dp.attempts.size() == 1 && dp.timer == 1500);
  dp.tick(1500);
  dp.tick(1500);   // Waking twice at the same deadline still runs one pass.
  CHECK(dp.attempts.size() == 2 && dp.fNextConnect == 2000 && dp.timer == 2000);
  dp.tick(2000);
  CHECK(dp.attempts.size() == 3 && dp.fStreamOnline && dp.published && dp.fSession.current(dp.published));
  CHECK(!dp.fNextConnect && !dp.terminal && dp.timer == 2050 && !dp.disconnects && !dp.aux.closes);
  for (size_t i = 0; i < dp.attempts.size(); ++i)
    CHECK(dp.attempts[i].generation == i + 1 && dp.attempts[i].time == 1000 + i * retryMs && dp.attempts[i].width == 3840);
  dp.tick(2500);
  CHECK(dp.attempts.size() == 3 && dp.fStreamOnline && !dp.fNextConnect);

  PianoDp early;
  early.start();
  for (unsigned n = 1; n <= 200; ++n) {
    CHECK(early.fNextConnect == 1000 + n * retryMs);
    early.tick(early.fNextConnect);
  }
  CHECK(early.attempts.size() == 201 && !early.terminal && !early.fConnectTries);
  early.fallback = Result::ok;
  early.tick(early.fNextConnect);
  CHECK(early.fStreamOnline && early.attempts.back().width == 3840);
}

// The tries of a trained link are counted over the passes a busy DPU makes of them.
void mixed()
{
  PianoDp dp;
  for (unsigned n = 0; n < 3; ++n) {
    dp.responses.push_back(Result::backend);
    dp.responses.push_back(Result::busy);
  }
  dp.responses.push_back(Result::backend);
  dp.start();
  for (unsigned n = 1; n <= 3; ++n) {
    CHECK(dp.attempts.size() == 2 * n && dp.fNextConnect == 1000 + n * retryMs && dp.fConnectTries == n && !dp.terminal);
    dp.tick(dp.fNextConnect);
  }
  CHECK(dp.responses.empty() && dp.attempts.size() == 7 && dp.terminal == 1 && !dp.fNextConnect && !dp.fStreamOnline);
  for (unsigned i = 0; i < 20; ++i) dp.tick(dp.now + retryMs);
  CHECK(dp.attempts.size() == 7 && dp.terminal == 1);
}

void newTicket()
{
  for (bool sleep : {false, true}) {
    PianoDp dp(6);
    dp.fallback = Result::backend;
    dp.start();
    CHECK(dp.attempts.size() == 4 && dp.terminal == 1 && !dp.fNextConnect);
    const auto generation = dp.fTicket.generation;
    if (sleep) dp.sleep();
    else dp.unplug();
    CHECK(!dp.fNextConnect && !dp.fTicket.current() && !dp.aux.active());
    dp.issueTicket();
    CHECK(dp.fTicket.generation != generation);
    dp.start();
    CHECK(dp.attempts.size() == 8 && dp.terminal == 2 && !dp.fNextConnect);
  }
}

void invalidation()
{
  // The display goes while its modes are tried: no more of them, no retry, no refusal; the pass that follows gives the PHY back.
  PianoDp dp;
  dp.goneAt = 1;
  dp.start();
  CHECK(dp.attempts.size() == 1 && !dp.fNextConnect && !dp.terminal && dp.aux.active());
  dp.pass();
  CHECK(!dp.aux.active() && dp.aux.closes == 1 && !dp.fRoute);
  dp.tick(1500);
  CHECK(dp.attempts.size() == 1 && !dp.timer && !portKicks);

  PianoDp sleeping;
  sleeping.start();
  CHECK(sleeping.fNextConnect == 1500);
  sleeping.sleep();
  CHECK(!sleeping.fNextConnect && !sleeping.fTicket.current() && !sleeping.aux.active());
  sleeping.tick(1500);
  CHECK(sleeping.attempts.size() == 1 && !sleeping.timer);
}

void refusal()
{
  PianoDp dp(3);
  constexpr uint32_t qhdPixels = 2720u * 1481u, uhdPixels = 4400u * 2250u;
  dp.fModes.modes[0] = {{2720, 2560, 32, 80, 48, true}, {1481, 1440, 5, 33, 3, false}, 241700000,
                        uint32_t(((uint64_t(241700000) << 16) + qhdPixels / 2) / qhdPixels)};
  dp.fModes.modes[1] = kTest1080p60;
  dp.fModes.modes[2] = {{4400, 3840, 88, 296, 176, true}, {2250, 2160, 10, 72, 8, true}, 297000000,
                        uint32_t(((uint64_t(297000000) << 16) + uhdPixels / 2) / uhdPixels)};
  dp.fModes.modes[0].pixelHz = 245000000;
  dp.fModes.modes[0].refresh16_16 = uint32_t(((uint64_t(245000000) << 16) + qhdPixels / 2) / qhdPixels);
  dp.responses = {Result::mode, Result::ok};
  dp.start();
  CHECK(dp.attempts.size() == 2 && dp.attempts[0].width == 2560 && dp.attempts[1].width == 1920);
  CHECK(dp.logged("D5: 2560x1440@61 refused: the timing takes more than two mixers") == 1);
  CHECK(dp.logged("D5 obs route 1 gen 2: 3840x2160@30 not tried: an earlier candidate (1920x1080) was accepted") == 1);
  CHECK(dp.fStreamOnline && dp.published == 2 && dp.fSession.generation() == 2);
}

void irqRetry()
{
  PianoDp dp(1);
  dp.fallback = Result::ok;
  dp.start(false);
  // An IRQ status read failed: it is repeated in a pass of its own 100 ms later.
  dp.aux.irqPending = true;
  dp.aux.irqReadFailures = 1;
  const uint64_t generation = dp.published;
  dp.tick(1000);
  dp.tick(1099);
  CHECK(dp.aux.irqReads == 0 && !portKicks);
  dp.tick(1100);
  CHECK(portKicks == 1);
  dp.tick(1101);
  CHECK(portKicks == 1);   // asked for once
  dp.pass();
  CHECK(dp.aux.irqReads == 1 && dp.aux.irqPending);
  dp.tick(1201);
  CHECK(portKicks == 2);
  dp.pass();
  CHECK(dp.aux.irqReads == 2 && !dp.aux.irqPending);
  CHECK(dp.published == generation && dp.fStreamOnline && !dp.disconnects);
  dp.aux.irqPending = true;
  dp.tick(1250);
  dp.unplug();
  dp.tick(1350);
  CHECK(!dp.aux.active() && dp.aux.irqReads == 2 && portKicks == 2);
}

void publish()
{
  PianoDp dp(3);
  dp.fLink = {kDpHbr2Khz, 2};
  // The EDID preferred 3840x2160@60 (594 MHz) does not fit two HBR2 lanes: the admitted list in preference order
  // starts with UHD30 (297 MHz), then 1440p60, then 1080p60; the true native size stays 3840x2160.
  constexpr uint32_t qhdPixels = 2720u * 1481u, uhdPixels = 4400u * 2250u;
  dp.fModes.modes[0] = {{4400, 3840, 88, 296, 176, true}, {2250, 2160, 10, 72, 8, true}, 297000000,
                        uint32_t(((uint64_t(297000000) << 16) + uhdPixels / 2) / uhdPixels)};
  dp.fModes.modes[1] = {{2720, 2560, 32, 80, 48, true}, {1481, 1440, 5, 33, 3, false}, 241500000,
                        uint32_t(((uint64_t(241500000) << 16) + qhdPixels / 2) / qhdPixels)};
  dp.fModes.modes[2] = kTest1080p60;
  dp.fModes.nativeWidth = 3840;
  dp.fModes.nativeHeight = 2160;
  dp.responses = {Result::ok};
  dp.start();
  CHECK(dp.attempts.size() == 1 && dp.attempts[0].width == 3840 && dp.fStreamOnline && dp.published == 1);
  const auto &p = dp.publishedModes;
  CHECK(p.timingId == dp.fModes.timingId(0) && p.count == 3 && p.nativeWidth == 3840 && p.nativeHeight == 2160 &&
        p.nativeIndex == 0);
  CHECK(p.clocks == (std::vector<uint32_t>{297000000, 241500000, 148500000}));
  CHECK(p.ids == (std::vector<uint32_t>{dp.fModes.timingId(0), dp.fModes.timingId(1), dp.fModes.timingId(2)}));
  const uint32_t saved = p.ids[2];
  dp.unplug();
  dp.issueTicket();
  // The list of a narrower link (buildDpExternalModes): the ids stay with their timings.
  dp.fLink = {kDpHbrKhz, 2};
  dp.fModes.modes[0] = dp.fModes.modes[2];
  dp.fModes.timingIds[0] = dp.fModes.timingIds[2];
  dp.fModes.count = 1;
  dp.responses = {Result::ok};
  dp.start();
  CHECK(dp.attempts.size() == 2);
  CHECK(p.count == 1 && p.timingId == saved && p.ids[0] == saved && p.clocks[0] == 148500000);
}

void switchMode()
{
  PianoDp dp;
  const auto told = [&dp](const char *part) {   // machdep.piano_dp_state
    char b[DpWay::kText];
    pianoobserve::Text t{b, sizeof b};
    dp.fWay.text(t, nullptr, clockMs);
    return std::strstr(b, part) != nullptr;
  };
  dp.fallback = Result::ok;
  dp.start();
  const uint32_t uhd = dp.fModes.timingId(0), hd = dp.fModes.timingId(1);
  const uint64_t generation = dp.published;
  Request request{.action = Action::setMode, .generation = generation, .timingId = hd};
  dp.disconnectBusy = true;
  CHECK(dp.chooseMode(request) == kIOReturnBusy && dp.fSession.current(generation) && dp.fStreamOnline);
  CHECK(told("changes=1 last: 1920x1080@60 failed: the sound or the display engine was busy"));
  dp.disconnectBusy = false;
  // The worker reads the monitor at that moment, one second after the start: the change waits for it (W-658).
  dp.streamLock.held = true;
  lockHolder = [](IOLock *lock) { lock->held = false; };
  CHECK(dp.chooseMode(request) == kIOReturnSuccess && request.head.timingId == hd && !lockHolder && !dp.streamLock.held);
  CHECK(request.head.mode == kTest1080p60 && request.head.generation == dp.published && dp.published > generation);
  CHECK(!dp.fSession.current(generation) && dp.disconnects == 1 && dp.attempts.back().width == 1920);
  CHECK(dp.aux.trained() && !dp.aux.closes);
  CHECK(told("changes=2 last: 1920x1080@60 taken"));
  CHECK(dp.chooseMode(request) == kIOReturnOffline && dp.disconnects == 1);

  request = {.action = Action::setMode, .generation = dp.published, .timingId = uhd};
  dp.responses = {Result::backend, Result::ok};
  CHECK(dp.chooseMode(request) == kIOReturnAborted && request.head.timingId == hd);
  CHECK(request.head.generation == dp.published && dp.published > request.generation);
  CHECK(dp.fSelected.matches(dp.fLink, kTest1080p60));
  CHECK(told("3840x2160@") && told(" failed: the new mode did not start"));
  CHECK(dp.disconnects == 2 && dp.attempts[2].width == 3840 && dp.attempts[3].width == 1920);
  CHECK(dp.aux.trained() && !dp.aux.closes);

  request = {.action = Action::setMode, .generation = dp.published, .timingId = uhd};
  dp.responses = {Result::held};
  CHECK(dp.chooseMode(request) == kIOReturnAborted && !request.head.generation);
  CHECK(dp.fSession.generation() && !dp.fStreamOnline && dp.disconnects == 3 && dp.attempts.size() == 5);
  CHECK(!dp.fSession.current(dp.fSession.generation()));
  CHECK(told(" failed: the display engine still holds the old picture"));
}

void observe()
{
  PianoDp dp(1);
  dp.fLink = {540000, 2};
  dp.fModes.modes[0] = kTest1080p60;
  dp.responses = {Result::ok};
  dp.start();
  // Deliberately retain an asynchronous register sample to distinguish request from readback.
  CHECK(dp.logged("D5 obs route 1 gen 1 requested sync 1 misc 21 pixel 148500 kHz M/N 28175/102226 TU 2a/00310012/00270023") == 1);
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
  dp.unplug();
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
    CHECK(!portKicks && !dp.disconnects && !dp.aux.closes);
    CHECK(dp.loggedPrefix("D3 obs route 1 gen 1 DPCD 0x200-0x203 +1s after stream start: read failed (aux Timeout)") == 1);
    dp.tick(dp.now);
    CHECK(dp.fFrame > 62 && dp.fStreamOnline && dp.aux.sinkReads == 1);
  }

  // A genuine stall at the sample ends the stream in a pass, and the display stays dark until it comes anew.
  PianoDp dp;
  dp.responses = {Result::ok};
  dp.start();
  dp.tick(1750);
  dp.rasterStalled = true;
  dp.aux.sinkDelayMs = 1006;
  dp.aux.sinkReadStatus = DpAuxStatus::Timeout;
  dp.tick(2000);
  CHECK(dp.aux.sinkReads == 1 && portKicks == 1 && !dp.disconnects);
  dp.tick(dp.now + 50);
  CHECK(portKicks == 1);
  dp.pass();
  CHECK(!dp.fStreamOnline && !dp.published && dp.disconnects == 1 && dp.aux.closes == 1 && !dp.aux.trainings);
  CHECK(dp.withdrawals == 1);
  dp.tick(dp.now + 1000);
  CHECK(portKicks == 1 && !dp.aux.active());
  dp.rasterStalled = false;
  dp.fallback = Result::ok;
  dp.plug();
  CHECK(dp.aux.trainings == 1 && dp.fStreamOnline);
}

void terminal()
{
  for (Result result : {Result::ok, Result::stale, Result::mode, Result::backend, Result::held, Result::offline}) {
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
      CHECK(portKicks == 1);
      dp.pass();
      CHECK(dp.disconnects == 1 && !dp.fSession.generation());
    } else {
      dp.tick(2000);
    }
    CHECK(dp.attempts.size() == count && !dp.fNextConnect);
  }
  PianoDp narrower;
  narrower.responses = {Result::backend, Result::ok};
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

// Gives the port's owner the pass the worker asks for, if it does.
void settle(PianoDp &dp)
{
  const unsigned before = portKicks;
  dp.tick(dp.now + 10);
  if (portKicks != before) dp.pass();
}

// A display that sleeps, a system that does, a link that trains again and an unplug, through the passes of the port's owner.
void displaySleep()
{
  // The uhd timing is 30 Hz: the policy's default is the smaller 1080p60, and the 3840 timing is the one chosen.
  const DpExternalTiming uhdMode{{4400, 3840, 88, 296, 176, true}, {2250, 2160, 10, 72, 8, true}, 297000000, 30u << 16};
  PianoDp dp(2, false);
  dp.aux.uhd = true;
  dp.plug();
  CHECK(dp.fStreamOnline && dp.fAnnounced && dp.aux.trainings == 1 && dp.shown.mode == kTest1080p60);
  Request request{.action = Action::setMode, .generation = dp.published, .timingId = dp.fModes.timingId(1)};
  CHECK(dp.chooseMode(request) == kIOReturnSuccess && dp.shown.mode == uhdMode);
  const auto chosen = dp.shown;

  // It sleeps: the link closes and the PHY is the port's again; the head stays, dark. Nothing runs until it wakes.
  dp.fDisplayOn = false;
  settle(dp);
  CHECK(portKicks == 1 && !dp.aux.active() && !dp.fSession.generation() && !dp.fStreamOnline);
  CHECK(dp.shown.dark && dp.shown.generation == chosen.generation && !dp.withdrawals);
  for (unsigned i = 1; i <= 600; ++i) dp.tick(dp.now + 1000);
  CHECK(portKicks == 1 && dp.aux.trainings == 1 && dp.shown.dark && !dp.withdrawals);
  // It wakes in the mode that was chosen, not the first.
  dp.fDisplayOn = true;
  settle(dp);
  CHECK(portKicks == 2 && dp.aux.trainings == 2 && dp.fStreamOnline && !dp.withdrawals);
  CHECK(!dp.shown.dark && dp.shown.generation > chosen.generation && dp.shown.mode == uhdMode && dp.shown.timingId == chosen.timingId);

  // The system sleeps, with the display awake or asleep before it: no unplug, and the display's own sleep outlasts the system's.
  for (bool on : {true, false}) {
    dp.fDisplayOn = on;
    settle(dp);
    const unsigned trainings = dp.aux.trainings;
    dp.sleep();
    CHECK(!dp.aux.active() && dp.shown.dark && dp.shown.generation && !dp.withdrawals && dp.fDisplayOn == on);
    dp.wake();
    CHECK(dp.fStreamOnline == on && dp.aux.trainings == trainings + on && !dp.withdrawals && dp.fDisplayOn == on);
  }
  dp.fDisplayOn = true;
  settle(dp);
  CHECK(dp.fStreamOnline && dp.shown.mode == uhdMode);

  // The wake reaches the port's state while the worker still does something else: it judges by the pass it has had.
  dp.sleep();
  dp.fPort.awake = true;
  dp.tick(dp.now + 10);
  CHECK(!dp.withdrawals && dp.shown.dark);
  dp.wake();
  CHECK(dp.fStreamOnline && !dp.withdrawals);

  // The port changes while the link trains for the wake: the pass is cut short, and the next one brings the picture.
  dp.fDisplayOn = false;
  dp.tick(dp.now + 10);
  dp.pass();
  dp.fDisplayOn = true;
  dp.aux.staleInTraining = true;
  dp.tick(dp.now + 10);
  dp.pass();
  CHECK(!dp.aux.active() && !dp.fStreamOnline && !dp.withdrawals && dp.shown.dark);
  dp.aux.staleInTraining = false;
  dp.pass();
  CHECK(dp.fStreamOnline && !dp.withdrawals);

  // A busy DPU at the wake: still no unplug.
  dp.fDisplayOn = false;
  settle(dp);
  dp.fDisplayOn = true;
  dp.responses = {Result::busy};
  settle(dp);
  CHECK(!dp.fStreamOnline && dp.fNextConnect && dp.shown.dark && !dp.withdrawals);
  dp.tick(dp.fNextConnect);
  CHECK(dp.fStreamOnline && dp.shown.mode == uhdMode);

  // The way back up fails for every mode: a display without a picture is not one.
  dp.fDisplayOn = false;
  settle(dp);
  dp.fDisplayOn = true;
  dp.fallback = Result::backend;
  settle(dp);
  CHECK(!dp.fStreamOnline && !dp.fNextConnect && dp.withdrawals == 1 && !dp.shown.generation && !dp.fAnnounced && !dp.fChosenTimingId);
  dp.tick(dp.now + 1000);
  CHECK(dp.withdrawals == 1);
}

void displayUnplug()
{
  PianoDp dp(1, false);
  dp.plug();
  CHECK(dp.fStreamOnline && !dp.withdrawals);
  dp.fChosenTimingId = dp.fCurrentTimingId;
  dp.fDisplayOn = false;
  settle(dp);
  CHECK(dp.shown.dark && !dp.withdrawals);
  // Unplugged in its sleep: away at once, and the next plug is awake.
  dp.unplug();
  CHECK(dp.withdrawals == 1 && !dp.shown.generation && !dp.fChosenTimingId && !dp.fDisplayOn);
  dp.plug();
  CHECK(dp.fDisplayOn && dp.fStreamOnline && dp.withdrawals == 1);
  // Unplugged while the system sleeps: away with the first pass after.
  dp.sleep();
  dp.port.hpd = false;
  dp.port.lanes = 0;
  CHECK(dp.shown.generation && dp.withdrawals == 1);
  dp.wake();
  CHECK(!dp.shown.generation && dp.withdrawals == 2 && !dp.aux.active());
}

// The route follows the passes of the port's owner, and nothing of it is left when a pass returns.
void passes()
{
  PianoDp dp(1, false);
  dp.pass();
  CHECK(!dp.aux.routeAttempts && !dp.timer);   // nothing there: no timer runs
  dp.plug();
  CHECK(dp.aux.trainings == 1 && dp.fStreamOnline && dp.published && dp.timer == dp.now + 50);
  const auto first = dp.published;
  dp.pass();   // the port's other business
  CHECK(dp.aux.trainings == 1 && dp.published == first && !dp.aux.closes && !dp.aux.irqReads);
  ++dp.port.irqs;
  dp.pass();
  CHECK(dp.aux.irqReads == 1 && dp.published == first);
  portStale = true;   // after the pass: a change that is not the display's does not end its stream
  dp.tick(dp.now + 50);
  CHECK(dp.fStreamOnline && dp.published == first && dp.fTicket.current() && !portKicks);
  dp.plug();   // another display on the same route
  CHECK(dp.aux.trainings == 2 && dp.aux.closes == 1 && dp.disconnects == 1 && dp.published > first);
  dp.port.lanes = 2;   // the dock wants its USB 3 lanes
  dp.pass();
  CHECK(dp.aux.trainings == 3 && dp.aux.closes == 2 && dp.fStreamOnline);
  dp.port.orientation = 1;
  dp.pass();
  CHECK(dp.aux.trainings == 4 && dp.aux.closes == 3 && dp.fStreamOnline);
  dp.unplug();
  CHECK(!dp.aux.active() && !dp.published && dp.disconnects == 4 && !dp.timer && !portKicks);
}

void sleepPass()
{
  PianoDp dp(1, false);
  dp.plug();
  dp.sleep();
  CHECK(!dp.aux.active() && !dp.published && dp.disconnects == 1 && !dp.timer && !slept);
  dp.wake();
  CHECK(dp.aux.trainings == 2 && dp.fStreamOnline && dp.published);
  // The DPU needs a moment: the sleep waits for it, and no longer than three tries.
  dp.aux.mayHold = true;
  dp.busyDisconnects = 2;
  dp.sleep();
  CHECK(!dp.aux.active() && slept == 200);
  dp.wake();
  CHECK(dp.fStreamOnline);
  slept = 0;
  dp.disconnectBusy = true;
  dp.sleep();
  CHECK(dp.aux.active() && dp.aux.restorePending() && slept == 300 && !dp.fStreamOnline);
  dp.disconnectBusy = false;
  dp.wake();   // what was left is closed first, then the display comes back
  CHECK(!dp.aux.restorePending());
  CHECK(dp.aux.trainings == 4 && dp.fStreamOnline);
}

void cutShort()
{
  PianoDp dp(1, false);
  dp.aux.staleInTraining = true;
  dp.plug();
  CHECK(!dp.aux.active() && !dp.aux.trainings && dp.aux.closes == 1);   // the PHY is the owner's again
  dp.aux.staleInTraining = false;
  dp.pass();
  CHECK(dp.aux.trainings == 1 && dp.fStreamOnline);
}

void lateRoute()
{
  PianoDp dp(1, false);
  dp.aux.routeErrors = 2;
  dp.plug();
  CHECK(!dp.aux.active() && dp.aux.routeAttempts == 1 && dp.timer == dp.now + 250);
  dp.tick(1249);
  CHECK(!portKicks);
  dp.tick(1250);
  CHECK(portKicks == 1);
  dp.pass();
  dp.tick(1500);
  dp.pass();
  CHECK(portKicks == 2 && dp.aux.routeAttempts == 3 && dp.aux.trainings == 1 && dp.fStreamOnline);

  PianoDp never(1, false);
  never.aux.routeErrors = 1000;
  never.plug();
  for (unsigned i = 0; i < 400; ++i) {
    const unsigned kicks = portKicks;
    never.tick(never.now + 250);
    if (portKicks != kicks) never.pass();
  }
  CHECK(portKicks == 60 && never.aux.routeAttempts == 61 && !never.fRouteRetryDue);
  never.aux.routeErrors = 0;
  never.plug();
  CHECK(never.fStreamOnline);
}

// The display's way (DpWay.h) through the worker's own code: machdep.piano_dp_state and its lines.
void displayWay()
{
  PianoDp dp(1, false);
  const auto notice = [&](uint8_t mux, uint8_t pin, bool hpd) {
    PortEvent e{.valid = true};
    e.mux = mux; e.pin = pin; e.hpd = hpd; e.dp = pin != 0; e.svid = pin ? kSvidDp : 0;
    dp.fWay.notified(e, clockMs);
  };
  const auto shows = [&](const char *part) {
    char b[DpWay::kText];
    pianoobserve::Text t{b, sizeof b};
    dp.fWay.text(t, nullptr, clockMs);
    const bool found = std::strstr(b, part) != nullptr;
    if (!found) std::fprintf(stderr, "%s-- %s\n", b, part);
    return found;
  };
  notice(kMuxDp4, 3, true);
  dp.fallback = Result::busy;
  dp.plug();
  CHECK(shows("at=link waits=the output is busy"));
  for (unsigned i = 1; i <= 10; ++i) dp.tick(dp.now + retryMs);
  CHECK(dp.loggedPrefix("display: stopped after link: the output is busy") == 1);
  dp.fallback = Result::ok;
  dp.tick(dp.now + retryMs);
  dp.tick(dp.now + 50);
  CHECK(shows("at=frames waits=- plug=1") && shows("mode: 1920x1080@60\n") == (dp.shown.mode == kTest1080p60));
  CHECK(dp.loggedPrefix("display: +") == 6);   // plug, mode, hpd, link, stream, frames
  const size_t lines = dp.lines.size();
  for (unsigned i = 0; i < 15; ++i) dp.tick(dp.now + 50);
  CHECK(dp.loggedPrefix("display: ") == 7 && dp.lines.size() == lines);

  dp.fDisplayOn = false;
  settle(dp);
  CHECK(shows("at=hpd waits=fixture") && shows("last: after=frames why=fixture"));
  dp.fDisplayOn = true;
  settle(dp);
  CHECK(shows("at=frames waits=-"));
  dp.sleep();
  CHECK(shows("at=hpd waits=the system sleeps"));
  dp.wake();
  dp.tick(dp.now + 50);
  CHECK(shows("at=frames waits=-"));
  dp.rasterStalled = true;
  dp.tick(dp.now + 250);
  CHECK(dp.logged("display: stopped after frames: the display engine stopped: no frame for 250 ms, or dark") == 1);
  dp.pass();   // the link is closed, and nothing but the port's next pass opens it again
  CHECK(shows("at=hpd waits=the display engine stopped"));
  dp.rasterStalled = false;
  dp.pass();
  dp.tick(dp.now + 50);
  CHECK(shows("at=frames waits=-"));
  notice(kMuxNone, 0, false);
  dp.unplug();
  CHECK(shows("at=none waits=nothing is plugged in") && shows("why=unplugged"));

  // The port's PHY does not come up: it is tried again and again, and said once.
  PianoDp never(1, false);
  PortEvent e{.valid = true};
  e.mux = kMuxDp4; e.pin = 3; e.hpd = e.dp = true; e.svid = kSvidDp;
  never.fWay.notified(e, clockMs);
  never.aux.routeErrors = 1000;
  never.plug();
  for (unsigned i = 0; i < 20; ++i) {
    never.tick(never.now + 250);
    never.pass();
  }
  CHECK(never.logged("display: stopped after hpd: host fixture PHY") == 1);
}

void liveSwitch()
{
  PianoDp dp(1, false);
  dp.plug();
  dp.level = 0;
  dp.tick(dp.now + 50);
  CHECK(portKicks == 1 && dp.fStreamOnline);
  dp.pass();
  CHECK(!dp.aux.active() && !dp.fStreamOnline && dp.disconnects == 1);
  dp.tick(dp.now + 1000);
  CHECK(portKicks == 1);
  dp.level = 3;
  dp.tick(dp.now + 1000);
  CHECK(portKicks == 2);
  dp.pass();
  CHECK(dp.aux.trainings == 2 && dp.fStreamOnline);
}
} // namespace

int main(int argc, char **argv)
{
  CHECK(argc == 2);
  const std::string_view scenario = argv[1];
  std::fprintf(stderr, "PianoDp connect retry: %s\n", argv[1]);
  if (scenario == "recovery") recovery();
  else if (scenario == "display-sleep") displaySleep();
  else if (scenario == "display-unplug") displayUnplug();
  else if (scenario == "mixed") mixed();
  else if (scenario == "invalidation") invalidation();
  else if (scenario == "new-ticket") newTicket();
  else if (scenario == "refusal") refusal();
  else if (scenario == "irq-retry") irqRetry();
  else if (scenario == "mode-switch") switchMode();
  else if (scenario == "publish") publish();
  else if (scenario == "observe") observe();
  else if (scenario == "sound") sound();
  else if (scenario == "observe-timeout") observeTimeout();
  else if (scenario == "terminal") terminal();
  else if (scenario == "passes") passes();
  else if (scenario == "sleep-pass") sleepPass();
  else if (scenario == "cut-short") cutShort();
  else if (scenario == "late-route") lateRoute();
  else if (scenario == "live-switch") liveSwitch();
  else if (scenario == "way") displayWay();
  else CHECK(false);
  std::printf("PianoDp %s: %u checks passed\n", argv[1], checks);
}
