// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpPort.h"
#include "DpSession.h"
#include "DpuDpScanout.h"
#include <cstdio>
#include <cstdlib>
#include <deque>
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
enum { kIOReturnSuccess, kIOReturnBusy };
struct IOLock { bool held = false; };
void IOLockLock(IOLock *lock) { CHECK(!lock->held); lock->held = true; }
void IOLockUnlock(IOLock *lock) { CHECK(lock->held); lock->held = false; }
void IOSimpleLockLock(IOLock *lock) { IOLockLock(lock); }
void IOSimpleLockUnlock(IOLock *lock) { IOLockUnlock(lock); }
struct IOService {
  static IOService *serviceMatching(const char *) { CHECK(false); return nullptr; }
  static IOService *copyMatchingService(IOService *) { CHECK(false); return nullptr; }
  void release() { CHECK(false); }
};
struct Board {
  bool startStream(DpLink, uint32_t, const DpMsaTu &) { CHECK(false); return false; }
  bool stopStream() { CHECK(false); return false; }
};
Board dpBoard() { return {}; }

struct Aux {
  DpTrainingTicket ticket;
  bool ownsRoute = true, trainedLink = true, watchRoute = true;
  unsigned closes = 0;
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
    return true;
  }
  void forget() { CHECK(false); }
  bool sendVideo() { CHECK(false); return false; }
  bool quiesceVideo() { CHECK(false); return false; }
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

  explicit PianoDp(size_t modes = 2)
  {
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
  void note(std::string_view format, ...)
  {
    if (format.starts_with("DP stream refused:")) ++terminal;
    if (format.find("resource retry budget exhausted") != format.npos) ++exhaustionLogs;
    if (format.starts_with("D5:")) ++modeRefusals;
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
      case Action::query:
        CHECK(fStreamOnline && fSession.generation() == published);
        request.head.generation = published;
        request.head.frame = fFrame + 1;
        break;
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
  else if (scenario == "terminal") terminal();
  else CHECK(false);
  std::printf("PianoDp %s: %u checks passed\n", argv[1], checks);
}
