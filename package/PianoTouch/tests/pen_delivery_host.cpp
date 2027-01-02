// SPDX-License-Identifier: BSD-2-Clause-Patent
// The pen from its packets to macOS, through PianoTouch.cpp's own functions (pen_delivery_sources.py takes them out by name; the whole
// source needs the kernel's headers): the M80p's Bluetooth reports into PianoPenReports, the controller's bursts into frame(), the
// commands the controller gets, and the tablet events and touches that come out. What stands in for the kernel and for the controller is
// in the first part; the events are read as the SDK's IOLLEvent.h declares them. Built by run-pen-delivery-host.sh; not standalone.
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <IOKit/IOReturn.h>
#include <IOKit/hidsystem/IOHIDParameter.h>
#include <IOKit/hidsystem/IOLLEvent.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>
#include "PanelNumbers.h"
#include "PenEvents.h"
#include "PenFixture.h"
#include "PenMaps.h"
#include "TouchInject.h"
#include "TouchTrace.h"
#include "InjectMove.h"
#include "TouchNative.h"
#include "TouchTrackpad.h"
#include "TouchPace.h"
#include "TouchPower.h"
#include "TouchWake.h"
#include "PianoHidActivity.h"

static unsigned checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

// ------------------------------------------------------------------------------------------------------------------- the kernel
using namespace pianotouch;
#define AbsoluteTime uint64_t   // as the kernel's headers have it
enum IOHIDReportType { kIOHIDReportTypeInput, kIOHIDReportTypeOutput };
#define IOMax(a, b) ((a) > (b) ? (a) : (b))

static uint64_t gNow = 100000;   // ms
static uint64_t nowMs() { return gNow; }
static void IOSleep(unsigned ms) { gNow += ms; }
static uint64_t mach_absolute_time() { return gNow * 1000000; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
static std::string gLastNote;   // the frame thread's and the tests', not the race's
static bool gNotes = true;
static void note(const char *f, ...)
{
  if (!gNotes) return;
  char line[256];
  va_list a;
  va_start(a, f);
  vsnprintf(line, sizeof line, f, a);
  va_end(a);
  gLastNote = line;
}
static void append(char *line, size_t size, size_t &used, const char *fmt, ...)
{
  va_list a;
  va_start(a, fmt);
  const int n = vsnprintf(line + used, size - used, fmt, a);
  va_end(a);
  CHECK(n >= 0 && used + size_t(n) < size);   // the sysctl's line holds all of it
  used += size_t(n);
}
static int piano_touch_stage;
static void stage(int, const char *) {}
static const char *hex(const uint8_t *, unsigned, char *out, size_t) { return out[0] = 0, out; }
static const char *command(int) { return ""; }

struct IOLock { std::mutex m; };   // a real one: ThreadSanitizer sees what it orders
static void IOLockLock(IOLock *l) { l->m.lock(); }
static void IOLockUnlock(IOLock *l) { l->m.unlock(); }
static std::atomic<int> gBlocks{0};   // allocated and not freed
static void *IOMallocZeroData(size_t n) { ++gBlocks; return calloc(1, n); }
static void IOFreeData(void *p, size_t) { --gBlocks; free(p); }
#define OSTypeAlloc(type) new type
#define OSSafeReleaseNULL(p) (delete (p), (p) = nullptr)

struct OSObject { virtual ~OSObject() = default; };
struct OSNumber : OSObject {
  uint64_t v;
  explicit OSNumber(uint64_t n) : v(n) {}
  uint32_t unsigned32BitValue() const { return uint32_t(v); }
  uint64_t unsigned64BitValue() const { return v; }
};
struct OSBoolean : OSObject {
  bool v;
  explicit OSBoolean(bool b) : v(b) {}
  bool isTrue() const { return v; }
};
struct OSData : OSObject {
  std::vector<uint8_t> bytes;
  explicit OSData(std::vector<uint8_t> b) : bytes(std::move(b)) {}
  const void *getBytesNoCopy() const { return bytes.data(); }
  unsigned getLength() const { return unsigned(bytes.size()); }
};
struct OSDictionary : OSObject {
  std::map<std::string, OSObject *> all;
  OSObject *getObject(const char *key) const { auto i = all.find(key); return i == all.end() ? nullptr : i->second; }
};
template <class T> T *castTo(OSObject *o) { return dynamic_cast<T *>(o); }
#define OSDynamicCast(type, o) castTo<type>(o)

static constexpr uint32_t kIOMessageServicePropertyChange = 7;
struct IOService : OSObject {
  std::map<std::string, uint64_t> properties;
  std::vector<std::string> messages;
  void setProperty(const char *key, bool v) { properties[key] = v; }
  void setProperty(const char *key, uint64_t v, unsigned) { properties[key] = v; }
  void messageClients(uint32_t type, void *argument) { CHECK(type == kIOMessageServicePropertyChange); messages.push_back(static_cast<char *>(argument)); }
  unsigned registered = 0;
  void registerService() { ++registered; }
  bool init() { return true; }
  bool attach(IOService *) { return true; }
  void detach(IOService *) {}
  virtual IOService *probe(IOService *, SInt32 *) { return this; }
  virtual bool start(IOService *) { return true; }
  virtual void stop(IOService *) {}
  virtual bool didTerminate(IOService *, IOOptionBits, bool *) { return true; }
  virtual IOReturn setProperties(OSObject *) { return kIOReturnUnsupported; }
  uint64_t getRegistryEntryID() const { return 0x1234; }
  std::map<std::string, OSObject *> above;   // what the plane has for it, its provider's too
  OSObject *getProperty(const char *key, int) const { auto i = above.find(key); return i == above.end() ? nullptr : i->second; }
};
static constexpr int gIOServicePlane = 0;
#define kIOHIDReportDescriptorKey "ReportDescriptor"
#define kIOHIDProductIDKey "ProductID"
static bool gPrivileged = true, gRoot = false;   // the console user; root
enum { kIOClientPrivilegeAdministrator, kIOClientPrivilegeConsoleUser };
struct IOUserClient {
  static IOReturn clientHasPrivilege(int, int what) { return (gPrivileged && what == kIOClientPrivilegeConsoleUser) || (gRoot && what == kIOClientPrivilegeAdministrator) ? kIOReturnSuccess : kIOReturnNotPrivileged; }
};
static int current_task() { return 0; }

struct IOMemoryDescriptor {
  std::vector<uint8_t> bytes;
  IOByteCount getLength() const { return bytes.size(); }
  IOByteCount readBytes(IOByteCount at, void *out, IOByteCount n) const
  {
    CHECK(at + n <= bytes.size());
    memcpy(out, bytes.data() + at, n);
    return n;
  }
};
struct IOHIDInterface : IOService {
  using Report = void (*)(OSObject *, AbsoluteTime, IOMemoryDescriptor *, IOHIDReportType, UInt32, void *);
  Report report = nullptr;
  OSObject *client = nullptr;
  bool refuses = false;
  bool open(IOService *who, IOOptionBits, Report callback, void *)
  {
    if (refuses) return false;
    client = who;
    report = callback;
    return true;
  }
  void close(IOService *) { report = nullptr; }
};
struct IOHIDEvent {
  uint32_t page, usage;
  NXEventExt event;
  static IOHIDEvent *vendorDefinedEvent(uint64_t, uint32_t page, uint32_t usage, uint32_t, UInt8 *data, uint32_t length, uint32_t = 0)
  {
    CHECK(length == sizeof(NXEventExt));
    auto *e = new IOHIDEvent{page, usage, {}};
    memcpy(&e->event, data, sizeof e->event);
    return e;
  }
  void release() { delete this; }
};
static std::vector<NXEventExt> gEvents;   // what macOS got of the pen
struct IOHIDEventService : IOService {
  void dispatchEvent(IOHIDEvent *e)
  {
    CHECK(e->page == 0xff00 && e->usage == 0x17);
    gEvents.push_back(e->event);
  }
  virtual IOReturn setSystemProperties(OSDictionary *) { return kIOReturnSuccess; }
};
static unsigned gTickles;
static void countTickle(int32_t, void *) { ++gTickles; }
static uint64_t clockNs() { return gNow * 1000000; }
namespace pianohid { struct SystemUserActivity : UserActivity { SystemUserActivity() : UserActivity(countTickle, clockNs) {} }; }
namespace pianoperf { enum { kTouch }; }
static struct { void notify(int) {} } gPerfInput;
static struct { void note() {} } gGpuBoost;
static unsigned contactBoosts;
static std::vector<uint64_t> boostMs;   // when
extern "C" void piano_gpu_contact_begin(void) { ++contactBoosts; boostMs.push_back(gNow); }
extern "C" void piano_dpu_display_input(void) {}

// --------------------------------------------------------------------------------------------------------------- the controller
struct Panel {
  uint32_t page = 0;
  uint8_t status = 0;
  bool takes = true, answers = true, keeps = true;
  std::vector<std::pair<uint8_t, unsigned>> commands;   // command and value; the pen's model as 0x7b
  bool scanning = false;
  uint8_t model = 0;

  static int xfer(void *self, const uint8_t *tx, uint8_t *rx, uint32_t len) { return static_cast<Panel *>(self)->transfer(tx, rx, len); }
  int transfer(const uint8_t *tx, uint8_t *rx, uint32_t len)
  {
    if (!answers) return -1;
    if (tx[0] == 0xff) return page = uint32_t(tx[1]) << 15 | uint32_t(tx[2]) << 7, 0;
    const uint32_t at = page + (tx[0] & 0x7f) - kEventCascadeE;
    if (!rx) {
      if (at == kEvHostCmd) {
        if (tx[1] == 0xbf) {
          CHECK(len == 6);
          commands.push_back({tx[2], le16(tx + 4)});
          if (takes && tx[2] == kCmdStylus) scanning = tx[4];
        } else {
          CHECK(len == 3 && tx[1] == kPenModelCommand);
          commands.push_back({tx[1], tx[2]});
          if (takes) model = tx[2];
        }
        status = takes ? 0 : tx[1];
      }
      return 0;
    }
    memset(rx, 0, len);
    if (at == kEvHostCmd) rx[2] = status;
    if (at == kEvFwInfo && keeps) memcpy(rx + 2, "\x21\xde\x3c\x28", 4);
    if (at == kEvResetComplete) rx[2] = kResetStateCalibrated;
    if (at == kHwRegs[0].trim - kEventCascadeE) memcpy(rx + 2, "\x0e\x00\x00\x32\x65\x03", 6);
    return 0;
  }
};

// ------------------------------------------------------------------------------------------------------------------- the driver
static constexpr const char *kPenScanProperty = "PianoPenScan", *kPenInUseProperty = "PianoPenInUse";
static struct { uint32_t level = 2, trace = 0, rotate = 1, baseline = 1, mode = 2, injectMs = 8; } gArgs;

static const stylus::PenCalibration kUnitPenCalibration = pensynthetic::kCalibration, kNoPen{};
static bool kUnitPenCalibrationPresent = true;   // false: our packages' driver, no numbers built in

class PianoPenService : public IOHIDEventService {
  static constexpr uint32_t kPageAppleVendor = 0xff00, kUsageNXEvent = 0x17;
  static constexpr uint16_t kTabletId = 0x5055, kGeneralStylus = 0x0802;
  uint32_t modifiers = 0, clickMs = 500;
  pianohid::SystemUserActivity activity;

public:
  IOReturn setSystemProperties(OSDictionary *properties) override;
  uint32_t doubleClickMs() const { return clickMs; }
  void post(const stylus::PenEvent &pen);
};

struct PianoTouch : IOService {
  enum class BusKind : uint8_t { none, geni, gpio };
  BusKind fBus = BusKind::geni;
  IOLock locks[4];
  IOLock *fInjectLock = &locks[0], *fScreenLock = &locks[1], *fPenLock = &locks[2];
  InjectScript scripts[2] = {};
  InjectScript *fInjectNext = &scripts[0], *fInjectPlay = &scripts[1];
  volatile bool fInjectPending = false;
  uint32_t fInjectPlayed = 0, fInjectRefused = 0;
  char fInjectStatus[160] = "none";
  bool screen = true, mt = true;
  bool *fScreen = &screen, *fMt = &mt;
  NativeRouter fNative;
  VirtualTrackpad fTrackpad;
  VirtualTrackpadDelivery fMtDelivery;
  FourFingerDoubleTap fFourTap;
  volatile uint8_t fTouchMode = kTouchModeDirect;
  volatile uint64_t fTouchModeMs = 0;
  const char *volatile fTouchModeBy = "start";
  bool fGlassLocked = false;
  uint8_t fUnlockedMode = kTouchModeDirect;
  volatile uint16_t fLongestLeap = 0;
  volatile uint32_t fTouchModeSwitches = 0, fMtSent = 0;
  bool fSwitchWaitClear = false, fGlassTouched = false;
  TrackpadBuffers mtBuffers, *fMtBuffers = &mtBuffers;
  NativeGpuBoost fGpuContacts;
  uint32_t fNativeSent = 0;
  bool fScreenInputBusy = false, fScreenReplacing = false, fFramesStopped = false;
  uint64_t fLastInteraction = 0;
  StaleIrq fStorm;
  StormDoze fDoze;
  IdleDoze fIdleDoze;
  TouchWakeMachine fMachine;
  Chip fChip;
  uint8_t tx[kMaxFrame] = {}, rx[kMaxFrame] = {}, fFrame[kMaxFrame] = {};
  std::unique_ptr<Matrix> matrix = std::make_unique<Matrix>();
  Matrix *fMatrix = matrix.get();
  Tracker fTracker;
  ContactTrace trace{}, *fTrace = &trace;
  uint32_t fContactLines = 0;
  FrameRecovery fRecovery;
  TouchPower fPower;
  TouchRearm fRearm, fPenHand;
  uint64_t fLastReadMs = 0, fPrevReadMs = 0, fStartedMs = 0, fLastContactMs = 0;
  ContactStall fStall;
  uint32_t fReads = 0, fData = 0, fGood = 0, fBad = 0, fInconsistent = 0, fHand = 0, fWdt = 0, fGaps = 0, fStale = 0, fShown = 9;
  uint32_t fTypes[8] = {}, fTypeCount[8] = {}, fWdtGapMs = 0, fFramesSinceStart = 0;
  uint8_t fWdtState = 0;
  FrameSequence fSequence;
  Quiet fQuiet;
  PatRotation fRotation = {0, 0, 0};
  const char *fRotationSource = "none";
  struct { bool ok = true; void mask() {} } fPin;
  stylus::StylusStream fStylus;
  PanelNumbers *fNumbers = nullptr, *volatile fNumbersNext = nullptr;
  IOLock *fNumbersLock = &locks[3];
  int fPanel = kPanelBoe;
  stylus::PenInput fPen{kUnitPenCalibration};
  stylus::PenPanel fPenPanel;
  stylus::PenScan fPenScan;
  stylus::PenForce fPenForce;
  PianoPenService service;
  PianoPenService *fPenService = &service;
  uint32_t fPenLinks[kPenKinds] = {};
  volatile uint8_t fPenModel = 0;
  volatile bool fPenAllowed = true;
  bool fPenPublished = false;

  Panel panel;
  MatrixConfig mc;
  int display = 1;
  unsigned downloads = 0, tips = 0;   // tips: the touches down in the last report
  std::atomic<unsigned> wakes{0};

  bool inputQuiescing() const { return false; }
  bool liveContact() const;
  void wakeWorker() { ++wakes; }
  int displayState(uint64_t) const { return display; }
  void burst(uint64_t, bool, bool) {}
  void park() {}
  void latchIrq() {}
  void pinsToGpio() {}
  bool geniUp() { return true; }
  bool firmware() { return ++downloads, panel.scanning = false, panel.keeps = true; }
  void nativeSwitch() {}
  void nativeCheck(const char *) { CHECK(nativeBalanced(fNative)); }
  void deliverNative(const NativeOut &o)
  {
    fNativeSent += o.count;
    for (unsigned i = 0; i < o.count; ++i) {
      tips = 0;
      for (unsigned s = 0; s < kScreenSlots; ++s) tips += (o.report[i][1 + s * kScreenSlotBytes] & kSlotTip) != 0;
    }
  }
  void deliverTrackpad(const TrackpadOut &o, uint64_t)
  {
    fMtSent += o.frameCount;
  }
  uint32_t touchMode() const { return __atomic_load_n(&fTouchMode, __ATOMIC_ACQUIRE); }
  bool switchTouchModeLocked(uint32_t nextMode, const char *why);
  void publishTouchMode();
  void lockChanged(bool locked);
  int setTouchMode(uint32_t mode, const char *why);

  bool startScanning();
  IOReturn setProperties(OSObject *properties) override;
  IOReturn numbersFrom(OSData *data);
  void takeNumbers(MatrixConfig &mc);
  void publishPen();
  void contacts(uint64_t now);
  void touches(uint64_t now);
  void lost(uint64_t now);
  void cancelTouches(uint64_t now);
  void penLink(bool connected, unsigned kind);
  void penCalibrate();
  void penStatus(char *out, size_t size);
  void penReport(const uint8_t *data, size_t bytes);
  void penStep();
  void penFrame(const uint8_t *packet, uint64_t now);
  void penHere(uint64_t now, bool was);
  void penPass(uint64_t now);
  void penGone();
  void penRestart();
  bool touchAccepting() const;
  void endInjected(uint64_t now);
  void quiesce();
  bool restore(const MatrixConfig &mc);
  // The trunk's serve loop: TouchWakeMachine onSleep -> quiesce(), reload -> restore() (TouchWorker.inc).
  void powerStep(PowerStep s, const MatrixConfig &mc, uint64_t now)
  {
    (void)now;
    if (powerEndsTouches(s)) quiesce();
    if (s == PowerStep::resume || s == PowerStep::unmute) restore(mc);
  }
  FrameResult frame(uint32_t readUs);
  void playInject(const MatrixConfig &mc);
};

static PianoTouch *volatile gPenTouch = nullptr;
class PianoPenReports : public IOService {
  IOHIDInterface *fInterface = nullptr;
  unsigned fKind = 0;
  static void report(OSObject *, AbsoluteTime, IOMemoryDescriptor *report, IOHIDReportType type, UInt32, void *);

public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  bool didTerminate(IOService *provider, IOOptionBits options, bool *defer) override;
};

#include PIANO_PEN_DELIVERY

// ---------------------------------------------------------------------------------------------------------------------- the rig
using pensynthetic::Planes;
struct Peak { unsigned row, col; };

static penfixture::FrameBytes fingerBurst(std::span<const Peak> peaks)
{
  constexpr unsigned kRows = 40, kCols = 60;
  penfixture::FrameBytes f{};
  uint8_t *p = f.data() + kTransportBytes;
  p[0] = 0xa5;
  p[24] = 2;
  p[48] = kCols;
  p[49] = kRows;
  p[56] = 1;
  for (unsigned n = 0; n < kRows * kCols; ++n) penfixture::writeLe(p + 64 + 2 * n, 1000, 2);
  for (const Peak &k : peaks)
    for (int r = -1; r <= 1; ++r)
      for (int c = -1; c <= 1; ++c)
        penfixture::writeLe(p + 64 + 2 * ((k.row + unsigned(r)) * kCols + k.col + unsigned(c)), 1000 + (r || c ? 300 : 700), 2);
  penfixture::putChecksum(p, 0, penfixture::payloadBytes);
  return f;
}

struct Rig {
  std::unique_ptr<PianoTouch> held = std::make_unique<PianoTouch>();
  PianoTouch &t = *held;
  IOHIDInterface interface;
  PianoPenReports pen;
  OSNumber product{kPenProductM80p};
  OSData map{{kProMap, kProMap + sizeof kProMap}};
  pensynthetic::Random random{0x1234567};
  uint16_t counter = 0;
  bool touching = false;   // what the panel says of the tip (packet +80)

  explicit Rig(bool learned = true, bool numbers = true)
  {
    if (!numbers) {   // our packages' driver: none built in
      kUnitPenCalibrationPresent = false;
      t.fPen.recalibrate(kNoPen);
      t.fPenService = nullptr;
      t.publishPen();
    }
    interface.above = {{kIOHIDProductIDKey, &product}, {kIOHIDReportDescriptorKey, &map}};
    gEvents.clear();
    gTickles = 0;
    gPrivileged = true;
    gPenTouch = &t;
    t.fChip.bus = {&t.panel, Panel::xfer, [](void *, unsigned ms) { gNow += ms; }, 256, 256};
    t.fChip.tx = t.tx;
    t.fChip.rx = t.rx;
    t.fChip.txBytes = t.fChip.rxBytes = sizeof t.tx;
    t.fChip.eventBuf = kEventCascadeE;
    matrixReset(*t.fMatrix, t.mc);
    trackerReset(t.fTracker, {});
    nativeReset(t.fNative, false);
    CHECK(t.startScanning() && !t.panel.scanning);
    t.panel.commands.clear();
    if (learned)
      for (unsigned i = 0; i < kProbeFrames + kRefFrames; ++i) fingers({});
    CHECK(!learned || t.fMatrix->haveReference);
  }
  ~Rig()
  {
    if (t.fPenService != &t.service) delete t.fPenService;
    for (PanelNumbers *n : {t.fNumbers, t.fNumbersNext})
      if (n) IOFreeData(n, sizeof(PanelNumbers));
    kUnitPenCalibrationPresent = true;
  }
  // One pass of the frame thread (serve): root's numbers, the power, the scan, a frame when there is one, the pen that stopped.
  FrameResult pass(const penfixture::FrameBytes *burst, unsigned ms = 4)
  {
    gNow += ms;
    t.takeNumbers(t.mc);
    t.powerStep(t.fPower.step(false, t.display), t.mc, gNow);
    t.penStep();
    FrameResult result = FrameResult::usable;
    if (burst && t.fPower.reading()) {
      memcpy(t.fFrame, burst->data(), burst->size());
      penfixture::writeLe(t.fFrame + kTransportBytes + 2, ++counter, 2);
      t.fPrevReadMs = t.fLastReadMs;
      t.fLastReadMs = gNow;
      result = t.frame(0);
      t.fRecovery.observed(result);
      if (interruptsContact(result) && (trackerLive(t.fTracker) || !nativeIdle(t.fNative))) t.lost(gNow);
    }
    t.penPass(gNow);
    return result;
  }
  FrameResult fingers(std::vector<Peak> peaks)
  {
    const auto f = fingerBurst(peaks);
    return pass(&f);
  }
  // The pen at a portrait place of the panel, its ring (rx, ry) from its tip.
  FrameResult at(int x, int y, int rx = 0, int ry = 0)
  {
    Planes planes = pensynthetic::pen(x, y, rx, ry, 4000, 2500, 0, random);
    planes.special = !touching;
    const auto f = penfixture::stylusFrame(0, &planes);
    return pass(&f);
  }
  FrameResult empty()
  {
    const Planes none;
    const auto f = penfixture::stylusFrame(0, &none);
    return pass(&f);
  }
  void send(std::vector<uint8_t> bytes, IOHIDReportType type = kIOHIDReportTypeInput)
  {
    IOMemoryDescriptor d{std::move(bytes)};
    interface.report(interface.client, 0, &d, type, 0, nullptr);
  }
  void force(int f)   // the tip presses, or not: the panel and Bluetooth say so at once
  {
    touching = f != 0;
    report(f);
  }
  void report(int f)
  {
    std::vector<uint8_t> r(15);
    r[0] = 5;
    r[1] = uint8_t(f);
    r[2] = uint8_t(f >> 8);
    send(r);
  }
  void connect(uint32_t which = kPenProductM80p, unsigned model = 1)
  {
    product.v = which;
    SInt32 score = 0;
    const unsigned before = pen.registered;
    CHECK(pen.probe(&interface, &score) == &pen && pen.start(&interface) && pen.registered == before + 1);
    pass(nullptr);
    CHECK(t.fPenScan.applied && t.panel.scanning && t.panel.model == model);
  }
  void disconnect() { bool defer = false; CHECK(pen.didTerminate(&interface, 0, &defer)); }
  // The kinds since the last call: E near, L left, m moved, d g u the tip, D G U with the lower side button.
  std::string kinds(std::vector<NXEventExt> *out = nullptr)
  {
    std::string s;
    for (const NXEventExt &e : gEvents) switch (e.payload.type) {
      case NX_TABLETPROXIMITY: s += e.payload.data.proximity.enterProximity ? 'E' : 'L'; break;
      case NX_MOUSEMOVED: s += 'm'; break;
      case NX_LMOUSEDOWN: s += 'd'; break;
      case NX_LMOUSEDRAGGED: s += 'g'; break;
      case NX_LMOUSEUP: s += 'u'; break;
      case NX_RMOUSEDOWN: s += 'D'; break;
      case NX_RMOUSEDRAGGED: s += 'G'; break;
      case NX_RMOUSEUP: s += 'U'; break;
      default: s += '?';
      }
    if (out) *out = gEvents;
    gEvents.clear();
    return s;
  }
  bool inUse() { return t.properties[kPenInUseProperty] != 0; }
  void stroke()   // the pen down at the panel's middle, three frames of it
  {
    for (int i = 0; i < 3; ++i) {
      force(3000);
      at(1068, 1600);
    }
    CHECK(kinds() == "Edgg");
  }
};

static float asFloat(int32_t bits) { float f; memcpy(&f, &bits, sizeof f); return f; }
static const NXTabletPointData &pointOf(const NXEventExt &e)
{
  return e.payload.type == NX_MOUSEMOVED || e.payload.type == NX_LMOUSEDRAGGED || e.payload.type == NX_RMOUSEDRAGGED
             ? e.payload.data.mouseMove.tablet.point : e.payload.data.mouse.tablet.point;
}

// ------------------------------------------------------------------------------------------------------------------- the traces
static void testConnection()
{
  Rig r;
  // No pen connected: no scan, and a type-29 frame that came anyway is no pen.
  r.at(1000, 1500);
  CHECK(r.t.panel.commands.empty() && r.kinds().empty());
  SInt32 score = 0;
  gPenTouch = nullptr;
  CHECK(!r.pen.probe(&r.interface, &score));   // no service for the pen: macOS keeps the device
  gPenTouch = &r.t;
  r.interface.refuses = true;
  CHECK(!r.pen.start(&r.interface) && !r.t.fPenModel && !r.pen.registered);
  r.interface.refuses = false;
  r.connect();
  const std::vector<std::pair<uint8_t, unsigned>> on = {{0x04, 1}, {0x7b, 1}}, off = {{0x04, 0}};
  CHECK(r.t.panel.commands == on && r.inUse() && r.t.messages == std::vector<std::string>{"PianoPenInUse"});
  for (int i = 0; i < 5; ++i) r.pass(nullptr);
  CHECK(r.t.panel.commands == on && r.t.messages.size() == 1);   // once, not each pass
  // Exit while drawing: the scan ends, and the press and the pen with it.
  r.stroke();
  r.t.panel.commands.clear();
  r.disconnect();
  r.pass(nullptr);
  CHECK(r.t.panel.commands == off && r.kinds() == "uL" && !r.inUse() && r.t.messages.size() == 2);
  r.at(1068, 1600);
  CHECK(r.kinds().empty());
}

// The Focus Pen Pro (a user's report: paired, and the driver refused it): its model for the controller, its range of force and its
// gestures, and a pen of the vendor nobody has shown us. A keyboard of the same vendor stays macOS's.
static std::vector<uint8_t> packed(const PanelNumbers &n);
static PanelNumbers someNumbers(int shift = 0, bool pen = true, int vendor = kVendorBoe);
static IOReturn deliver(PianoTouch &t, std::vector<uint8_t> bytes);
static void testOtherPens()
{
  Rig r;
  r.connect(kPenProductP81c, 3);
  const std::vector<std::pair<uint8_t, unsigned>> on = {{0x04, 1}, {0x7b, 3}};
  CHECK(r.t.panel.commands == on && r.inUse());
  std::vector<NXEventExt> e;
  for (int f : {1, 8192, 16383}) {
    r.force(f);
    r.at(1068, 1600);
  }
  r.force(0);
  r.send({2, 0x6e});   // squeezed
  r.at(1068, 1600);
  CHECK(r.kinds(&e) == "Edggu" && pointOf(e[1]).pressure == 8 && pointOf(e[2]).pressure == 32771 && pointOf(e[3]).pressure == 65535);
  r.force(500);
  r.at(1068, 1600);
  r.force(0);
  r.send({2, 0x58});   // tapped twice
  r.at(1068, 1600);
  CHECK(r.kinds(&e) == "DU" && pointOf(e[1]).buttons == NX_TABLET_BUTTON_PENUPPERSIDEMASK);
  std::vector<uint8_t> sensors(21);
  sensors[0] = 6;
  r.send(sensors);
  char line[512];
  r.t.penStatus(line, sizeof line);
  for (const char *has : {"connected=1 model=3 scan=3", " r2=2 ", " r5=6 ", " r6=1 ", "force_refused=0 force_hardest=16383", "penframes=6 ",
                          "kind=\"Focus Pen Pro (P81c)\""})
    if (!strstr(line, has)) { CHECK(!"in the status line"); printf("  %s: not in %s\n", has, line); }
  // The M80p beside it: the last that came is the one scanned for, and the other again once it goes.
  IOHIDInterface second;
  OSNumber m80p{kPenProductM80p};
  second.above = {{kIOHIDProductIDKey, &m80p}};   // no map: a pen we know needs none
  PianoPenReports its;
  SInt32 score = 0;
  CHECK(its.probe(&second, &score) && its.start(&second));
  r.pass(nullptr);
  CHECK(r.t.panel.model == 1 && r.t.fPenScan.applied == 1);
  bool defer = false;
  CHECK(its.didTerminate(&second, 0, &defer));
  r.pass(nullptr);
  CHECK(r.t.panel.model == 3 && r.t.fPenScan.applied == 3 && r.t.panel.scanning && r.inUse());
  r.disconnect();
  r.pass(nullptr);
  CHECK(!r.t.panel.scanning);
  r.connect(0x1234, 2);
  r.disconnect();
  OSData keyboard{{kKeyboardMap, kKeyboardMap + sizeof kKeyboardMap}};
  r.interface.above[kIOHIDReportDescriptorKey] = &keyboard;
  CHECK(!r.pen.probe(&r.interface, &score) && gLastNote.find("0x1234 NOT taken") != std::string::npos);
  r.interface.above.clear();
  CHECK(!r.pen.probe(&r.interface, &score));
}

// The Pro's own numbers come in a second form (the first stays what an older driver reads), in either order, and only its solver has them.
static void testProNumbers()
{
  for (bool proFirst : {false, true}) {
    gRoot = true;
    Rig r(true, false);
    PanelNumbers pro = someNumbers(3);
    std::swap(pro.pen, pro.pro);
    std::swap(pro.hasPen, pro.hasPro);
    CHECK(packed(pro).size() == kNumbersPenBytes);
    CHECK(deliver(r.t, packed(proFirst ? pro : someNumbers())) == kIOReturnSuccess);
    if (proFirst) r.pass(nullptr);   // taken one by one, or the second before the frame thread came to the first
    CHECK(deliver(r.t, packed(proFirst ? someNumbers() : pro)) == kIOReturnSuccess);
    r.pass(nullptr);
    CHECK(r.t.fNumbers->hasPen && r.t.fNumbers->hasPro && !r.t.fNumbersNext && r.t.fPenService);
    auto across = [&](uint32_t product, unsigned model) {
      r.connect(product, model);
      std::vector<NXEventExt> e;
      for (int i = 0; i < 6; ++i) r.at(1083, 1622);
      r.kinds(&e);
      r.disconnect();
      r.pass(nullptr);
      r.kinds();
      return asFloat(e.back().payload.location.x) * 3200;
    };
    const float mine = across(kPenProductM80p, 1), its = across(kPenProductP81c, 3), again = across(kPenProductM80p, 1);
    CHECK(std::abs(its - mine - 3) < 0.2f && std::abs(again - mine) < 0.01f);
    PanelNumbers csot = someNumbers(0, false, kVendorCsot);
    csot.keep(pro);
    CHECK(!csot.hasPro);   // another panel's
    gRoot = false;
  }
  // Without its own the Pro writes by the M80p's.
  const PanelNumbers one = someNumbers();
  CHECK(one.forPen(3) == &one.pen && one.forPen(1) == &one.pen && !someNumbers(0, false).forPen(3));
}

// The agent's word (the pen lies on its charger, or is turned off): from root or the console user only.
static void testAllowed()
{
  Rig r;
  r.connect();
  OSBoolean no{false}, yes{true};
  OSDictionary d;
  d.all["PianoPenScan"] = &no;
  gPrivileged = false;
  CHECK(r.t.setProperties(&d) == kIOReturnNotPrivileged);
  r.pass(nullptr);
  CHECK(r.t.panel.scanning);
  gPrivileged = true;
  r.stroke();
  CHECK(r.t.setProperties(&d) == kIOReturnSuccess);
  r.pass(nullptr);
  CHECK(!r.t.panel.scanning && r.kinds() == "uL" && !r.inUse());
  d.all["PianoPenScan"] = &yes;
  CHECK(r.t.setProperties(&d) == kIOReturnSuccess);
  r.pass(nullptr);
  CHECK(r.t.panel.scanning && r.inUse());
  // The rotation still arrives by the same call.
  OSNumber quarter{90};
  OSDictionary turn;
  turn.all[PAT_PROPERTY] = &quarter;
  CHECK(r.t.setProperties(&turn) == kIOReturnSuccess && r.t.fRotation.requested == 90);
}

// Hover: the pen's place in the landscape panel, 0..1 of it, and its tilt, both to the event WindowServer reads.
static void testHover()
{
  Rig r;
  r.connect();
  std::vector<NXEventExt> e;
  for (int i = 0; i < 20; ++i) CHECK(r.at(534, 2400, 0, 60) == FrameResult::usable);
  CHECK(r.kinds(&e) == "E" + std::string(20, 'm') && gTickles == 0);   // a pen over the glass is no user's doing
  const auto &near = e[0].payload.data.proximity;
  CHECK(near.vendorID == 0x22 && near.pointerType == NX_TABLET_POINTER_PEN && near.vendorPointerType == 0x0802 &&
        near.capabilityMask == 0x5c7);   // device ID, x, y, buttons, tilt x and y, pressure (IOLLEvent.h's bits)
  const NXEventExt &last = e.back();
  CHECK(last.payload.data.mouseMove.subType == NX_SUBTYPE_TABLET_POINT && pointOf(last).pressure == 0 && pointOf(last).buttons == 0);
  CHECK(last.extension.flags == (NX_EVENT_EXTENSION_LOCATION_TYPE_FLOAT | NX_EVENT_EXTENSION_LOCATION_DEVICE_SCALED));
  CHECK(std::abs(asFloat(last.payload.location.x) - 0.75f) < 0.005f && std::abs(asFloat(last.payload.location.y) - 0.25f) < 0.007f);
  // The ring lies toward +x of the landscape panel, and only there.
  CHECK(pointOf(last).tilt.x > 5000 && std::abs(pointOf(last).tilt.y) < 2800);
  // The fingers' orientation is the pen's: with y reversed the same electrodes are the other side.
  Rig other;
  other.connect();
  other.t.fPenPanel = {false, true};
  for (int i = 0; i < 20; ++i) other.at(534, 2400, 60, 0);
  other.kinds(&e);
  CHECK(std::abs(asFloat(e.back().payload.location.y) - 0.75f) < 0.007f && std::abs(pointOf(e.back()).tilt.x) < 2800);
  const int toward = pointOf(e.back()).tilt.y;
  Rig same;
  same.connect();
  for (int i = 0; i < 20; ++i) same.at(534, 2400, 60, 0);
  same.kinds(&e);
  CHECK(std::abs(asFloat(e.back().payload.location.y) - 0.25f) < 0.007f && toward > 5000 && pointOf(e.back()).tilt.y == -toward);
  // As far as this pen tells, 60 degrees, is two thirds of the 90 that are a tablet event's full scale.
  Rig flat;
  flat.connect();
  for (int i = 0; i < 20; ++i) flat.at(534, 2400, 0, 200);
  flat.kinds(&e);
  CHECK(pointOf(e.back()).tilt.x == 32767 * 2 / 3);
}

// A stroke: Bluetooth's force makes the press, and its end the lift.
static void testStroke()
{
  Rig r;
  r.connect();
  std::vector<NXEventExt> e;
  r.at(1068, 1600);
  for (int f : {1, 4096, 8191}) {
    r.force(f);
    r.at(1068, 1600);
  }
  r.force(0);
  r.at(1068, 1600);
  CHECK(r.kinds(&e) == "Emdggu" && gTickles == 1);   // one per 100 ms
  CHECK(pointOf(e[2]).pressure == 8 && e[2].payload.data.mouse.pressure == 1 && pointOf(e[2]).buttons == NX_TABLET_BUTTON_PENTIPMASK);
  CHECK(pointOf(e[3]).pressure == 32771 && pointOf(e[4]).pressure == 65535 && pointOf(e[5]).pressure == 0);
  CHECK(e[2].payload.data.mouse.eventNum == e[5].payload.data.mouse.eventNum && e[2].payload.data.mouse.click == 1);
  // The lower side button makes the press a right one, the upper is only told; both are over with their report.
  r.send({2, 0x4e});
  r.force(500);
  r.at(1068, 1600);
  r.force(0);
  r.send({2, 0x4b});
  r.at(1068, 1600);
  r.send({2, 0});
  r.at(1068, 1600);
  CHECK(r.kinds(&e) == "DUm" && pointOf(e[0]).buttons == (NX_TABLET_BUTTON_PENTIPMASK | NX_TABLET_BUTTON_PENLOWERSIDEMASK));
  CHECK(pointOf(e[1]).buttons == NX_TABLET_BUTTON_PENUPPERSIDEMASK && pointOf(e[2]).buttons == 0);
  // The modifier keys and the double-click speed macOS sends to the service.
  OSNumber shift{NX_SHIFTMASK}, slow{900000000};
  OSDictionary d;
  d.all[kIOHIDKeyboardGlobalModifiersKey] = &shift;
  d.all[kIOHIDClickTimeKey] = &slow;
  r.t.service.setSystemProperties(&d);
  r.at(1068, 1600);
  r.kinds(&e);
  CHECK(e.back().payload.flags == NX_SHIFTMASK && r.t.service.doubleClickMs() == 900);
}

// A report that is only its ID, one of another length, an output's; a frame whose pen part is damaged; a frame without the pen's
// signal.
static void testIdOnly()
{
  Rig r;
  r.connect();
  r.stroke();
  for (auto bad : std::vector<std::vector<uint8_t>>{{}, {5}, {2}, {5, 1}, {2, 0x4e, 0}}) r.send(bad);
  r.send({2, 0x4e}, kIOHIDReportTypeOutput);
  std::vector<uint8_t> over(15);
  over[0] = 5;
  over[1] = 0xff;
  over[2] = 0xff;
  r.send(over);
  r.at(1068, 1600);
  std::vector<NXEventExt> e;
  CHECK(r.kinds(&e) == "g" && pointOf(e[0]).pressure == 3000 * 65535 / 8191 && !(pointOf(e[0]).buttons & NX_TABLET_BUTTON_PENLOWERSIDEMASK));
  const Planes planes = pensynthetic::pen(500, 500, 0, 0, 4000, 2500, 0, r.random);
  auto f = penfixture::stylusFrame(0, &planes);
  uint8_t *p = f.data() + kTransportBytes;
  p[stylus::kStylusPlanesOffset] ^= 1;
  penfixture::putChecksum(p, 0, penfixture::payloadBytes);
  CHECK(r.pass(&f) == FrameResult::usable && r.kinds().empty() && r.t.fStylus.bad == 1 && r.t.fPen.near());
  r.at(1068, 1600);
  CHECK(r.kinds() == "g");   // the stroke goes on over it
  r.empty();
  CHECK(r.kinds() == "uL" && r.t.fPen.releases == 1);
  r.empty();
  CHECK(r.kinds().empty());
}

static void testLostContact()
{
  Rig r;
  r.connect();
  r.stroke();
  // The controller stops: 100 ms later the press ends where the pen was, and it is gone.
  const uint64_t last = gNow;
  while (gNow + 4 < last + stylus::kPenGoneMs) r.pass(nullptr);
  CHECK(r.kinds().empty());
  r.pass(nullptr);
  std::vector<NXEventExt> e;
  CHECK(r.kinds(&e) == "uL" && pointOf(e[0]).pressure == 0 && std::abs(asFloat(e[0].payload.location.x) - 0.5f) < 0.005f);
  CHECK(r.t.fPen.range.lost == 1 && r.t.panel.scanning);
  // Bluetooth stops: the line goes on as hard as it was, and ends when the pen leaves the glass, whatever the last force was.
  r.stroke();
  for (int i = 0; i < 50; ++i) r.at(1068, 1600);
  CHECK(r.kinds(&e) == std::string(50, 'g') && pointOf(e.back()).pressure == 3000 * 65535 / 8191);
  r.touching = false;
  for (int i = 0; i < 3; ++i) r.at(1068, 1600);
  CHECK(r.kinds() == "umm" && r.t.fPen.near());
  r.touching = true;   // and that force is not the next stroke's
  r.at(1068, 1600);
  CHECK(r.kinds(&e) == "d" && pointOf(e[0]).pressure == 8);
}

// GitHub #60: strokes at 240 frames a second over a link that brings a force each REPORT ms, LATE ms after it was pressed. The pen writes
// 120 ms, lifts and goes on in the air. Every stroke begins and ends on the glass, also a tap shorter than the link's interval.
static void testLateForces()
{
  for (const auto &[report, late] : std::vector<std::pair<unsigned, unsigned>>{{9, 5}, {15, 20}, {15, 60}}) {
    Rig r;
    r.connect();
    const uint64_t t0 = gNow;
    struct Contact { unsigned from, to; };   // ms; the last is a tap between two forces
    const std::vector<Contact> contacts = {{40, 160}, {240, 360}, {401, 409}};
    auto touches = [&](unsigned ms) {
      for (const Contact &c : contacts)
        if (ms >= c.from && ms < c.to) return true;
      return false;
    };
    auto place = [](unsigned ms) { return 600 + int(ms) * 3 / 2; };   // along the panel's long side, in the air as on the glass
    std::vector<unsigned> downs, ups, lastTouch;
    unsigned sent = 0;
    bool before = false, drawnInAir = false;
    float end = 0, touched = 0;
    for (unsigned ms = 4; ms < 600; ms += 4) {
      for (; sent + late <= ms; sent += report) {
        const bool pressed = touches(sent) || (sent >= report && touches(sent - 1));
        r.report(pressed ? 2000 + int(sent) : 0);
      }
      r.touching = touches(ms);
      r.at(1068, place(ms));
      CHECK(gNow == t0 + ms);
      std::vector<NXEventExt> events;
      r.kinds(&events);
      for (const NXEventExt &e : events) {
        const float x = asFloat(e.payload.location.x);
        if (e.payload.type == NX_LMOUSEDOWN) downs.push_back(ms);
        if (e.payload.type == NX_LMOUSEDRAGGED || e.payload.type == NX_LMOUSEDOWN) {
          drawnInAir |= !r.touching;
          touched = x;
        }
        if (e.payload.type == NX_LMOUSEUP) {
          ups.push_back(ms);
          end = x;
          CHECK(end == touched);
        }
      }
      if (before && !r.touching) lastTouch.push_back(ms);
      before = r.touching;
    }
    CHECK(!drawnInAir && downs == (std::vector<unsigned>{40, 240, 404}) && ups == lastTouch && ups.size() == 3);
    const auto &l = r.t.fPen.lifts;
    CHECK(l.count == 3 && l.pressed >= 2 && l.lateMs >= late - 4 && l.lateMs <= late + report + 4);
    CHECK(r.t.fPen.marks[0][1] && r.t.fPen.marks[1][0]);
    char line[768];
    r.t.penStatus(line, sizeof line);
    CHECK(strstr(line, " force_hz=") && strstr(line, " lifts=3 lift_pressed=") && strlen(line) < 500);
  }
}

// GitHub #60, W-660: the two times of a lift, as the report of a real lesson had them wrong. The frame's time is read before its force, so a
// force can be newer than the frame: its age is then none, not 2^32 - 1. And Bluetooth's "none" is late by when it came, not by when the
// panel next looked: a pen that is away for ten seconds keeps saying "none".
static void testLiftTimes()
{
  using namespace stylus;
  PenInput pen{kUnitPenCalibration};
  PenLifts &l = pen.lifts;
  PenForce f;
  auto force = [&](int raw, uint64_t ms) {
    const uint8_t data[kReportHead] = {kPenForceReport, uint8_t(raw), uint8_t(raw >> 8)};
    CHECK(f.report(data, sizeof data, ms));
  };
  force(0, 990);
  force(3000, 1001);
  l.frame(false, true, f.newest, 996);
  l.frame(true, false, f.newest, 1000);   // the force came between the frame's clock and the lock
  CHECK(l.count == 1 && l.pressed == 1 && l.ageMs == 0);
  force(0, 1020);
  for (uint64_t ms = 1035; ms <= 11000; ms += 15) force(0, ms);   // in the air, out of the panel's reach
  l.frame(false, false, f.newest, 11000);
  CHECK(l.lateMs == 20);
  // A force as old as it is, and a "none" that really came late.
  force(3000, 11100);
  l.frame(false, true, f.newest, 11104);
  l.frame(true, false, f.newest, 11140);
  CHECK(l.count == 2 && l.ageMs == 40);
  force(0, 11230);
  l.frame(false, false, f.newest, 11232);
  CHECK(l.lateMs == 90);
  // "None" before the lift, and a pen without one before the next stroke: no time.
  force(2000, 11300);
  l.frame(false, true, f.newest, 11300);
  force(0, 11310);
  l.frame(true, false, f.newest, 11312);
  force(0, 11800);
  l.frame(false, false, f.newest, 11801);
  CHECK(l.count == 3 && l.pressed == 2 && l.lateMs == 90);
  force(2000, 11900);
  l.frame(false, true, f.newest, 11900);
  l.frame(true, false, f.newest, 11910);
  l.frame(false, true, f.newest, 12500);
  force(0, 12600);
  l.frame(true, true, f.newest, 12600);
  CHECK(l.lateMs == 90);
}

// The lid and the wake: the display off ends the press, nothing passes while it is off, and the scan is on again after it, whether the
// controller kept its state or was loaded again.
static void testLidAndWake()
{
  for (bool kept : {true, false}) {
    Rig r;
    r.connect();
    r.stroke();
    r.t.display = 0;
    r.force(3000);
    r.at(1068, 1600);
    CHECK(r.kinds() == "uL" && r.t.fPower.muted());
    r.at(1068, 1600);
    CHECK(r.kinds().empty() && !r.t.fPen.near());
    r.t.panel.commands.clear();
    r.t.panel.scanning = false;   // the panel's sleep took it
    r.t.panel.keeps = kept;
    r.t.display = 1;
    r.pass(nullptr);
    CHECK(r.t.downloads == 1u && r.t.panel.scanning && r.t.panel.commands.back() == std::make_pair(uint8_t{0x7b}, 1u));
    CHECK(r.inUse() && r.t.messages.size() == 1);   // it never stopped being used
    r.force(3000);
    r.at(1068, 1600);
    CHECK(r.kinds() == "Ed");
  }
  // Away while the display was off: no scan after the wake.
  Rig r;
  r.connect();
  r.t.display = 0;
  r.pass(nullptr);
  r.disconnect();
  r.pass(nullptr);
  r.t.display = 1;
  r.pass(nullptr);
  CHECK(!r.t.panel.scanning && !r.inUse());
}

// The controller's restart (recovery) with the pen down.
static void testRecovery()
{
  Rig r;
  r.connect();
  r.stroke();
  r.t.lost(gNow);
  r.t.penGone();
  CHECK(r.t.restore(r.t.mc) && r.t.downloads == 1 && !r.t.panel.scanning);
  CHECK(r.kinds() == "uL");
  r.pass(nullptr);
  CHECK(r.t.panel.scanning);
  r.stroke();
}

// A command the controller does not take is not sent each pass; the next connection sends it again.
static void testNotTaken()
{
  Rig r;
  r.t.panel.takes = false;
  SInt32 score = 0;
  CHECK(r.pen.probe(&r.interface, &score) && r.pen.start(&r.interface));
  r.pass(nullptr);
  const size_t tried = r.t.panel.commands.size();
  CHECK(tried == 5 && !r.inUse());   // hostCommand's five
  for (int i = 0; i < 50; ++i) r.pass(nullptr);
  CHECK(r.t.panel.commands.size() == tried);
  r.t.panel.takes = true;
  r.disconnect();
  r.pass(nullptr);
  r.connect();
  r.stroke();
}

// WindowServer turns the position; the tilt turns here, clockwise, by the rotation the pen came near under.
static void testRotate()
{
  int32_t x0 = 0, tilt[4][2] = {};
  for (unsigned q = 0; q < 4; ++q) {
    Rig r;
    r.connect();
    r.t.fRotation.requested = 90 * q;
    std::vector<NXEventExt> e;
    for (int i = 0; i < 20; ++i) r.at(534, 2400, 30, 60);
    r.kinds(&e);
    if (!q) x0 = e.back().payload.location.x;
    CHECK(e.back().payload.location.x == x0);
    tilt[q][0] = pointOf(e.back()).tilt.x;
    tilt[q][1] = -pointOf(e.back()).tilt.y;
    r.t.fRotation.requested = 90 * ((q + 1) % 4);   // while it is near: the pen keeps its axes
    r.at(534, 2400, 30, 60);
    r.kinds(&e);
    CHECK(std::abs(pointOf(e.back()).tilt.x - tilt[q][0]) < 1200 && std::abs(-pointOf(e.back()).tilt.y - tilt[q][1]) < 1200);
  }
  CHECK(tilt[0][0] > 5000 && tilt[0][1] > 2000 && tilt[0][0] > tilt[0][1] + 1000);
  CHECK(tilt[1][0] == -tilt[0][1] && tilt[1][1] == tilt[0][0]);
  CHECK(tilt[2][0] == -tilt[0][0] && tilt[2][1] == -tilt[0][1]);
  CHECK(tilt[3][0] == tilt[0][1] && tilt[3][1] == -tilt[0][0]);
}

// The hand that writes: touches end as cancelled when the pen comes, none begins beside it, and one that rested through it stays out
// until the glass is clear.
static void testPalm()
{
  Rig r;
  r.connect();
  const unsigned before = contactBoosts;
  const std::vector<Peak> two = {{10, 10}, {10, 40}};
  for (int i = 0; i < 6; ++i) r.fingers(two);
  CHECK(nativeOpen(r.t.fNative) == 2 && r.t.tips == 2);
  r.at(1068, 1600);
  CHECK(r.kinds() == "Em" && nativeIdle(r.t.fNative) && r.t.fNative.cancels == 2 && !r.t.fNative.ups && !r.t.tips);
  for (int i = 0; i < 12; ++i) {
    r.fingers(two);
    r.at(1068, 1600);
  }
  CHECK(r.t.fNative.downs == 2 && !trackerLive(r.t.fTracker));
  CHECK(contactBoosts == before + 1);   // two fingers, repeated frames and pen cancellation
  r.empty();
  for (int i = 0; i < 12; ++i) r.fingers(two);   // the hand still lies there
  CHECK(!r.t.fPen.near() && r.t.fNative.downs == 2);
  r.fingers({});
  for (int i = 0; i < 6; ++i) r.fingers({{20, 30}});
  CHECK(r.t.fNative.downs == 3 && r.t.tips == 1 && contactBoosts == before + 2);
  // A finger down while the pen is only connected is a finger: connection alone excludes nothing.
  CHECK(r.t.panel.scanning);
  // The controller sends no finger frame while it sends the pen's: the hand that lay there is still no touch after it.
  for (int i = 0; i < 8; ++i) r.fingers({});
  for (int i = 0; i < 6; ++i) r.fingers(two);
  const uint32_t downs = r.t.fNative.downs;
  for (int i = 0; i < 5; ++i) r.at(1068, 1600);
  r.empty();
  for (int i = 0; i < 12; ++i) r.fingers(two);
  CHECK(r.t.fNative.downs == downs && nativeIdle(r.t.fNative));
  // Pen and hand leave together and the controller goes quiet, no clear frame: the next finger counts.
  for (int i = 0; i < 8; ++i) r.fingers({});
  r.at(1068, 1600);
  r.fingers(two);
  r.empty();
  CHECK(r.t.fPenHand.waiting);
  r.t.fQuiet.quiet = true;
  r.pass(nullptr);
  CHECK(!r.t.fPenHand.waiting);
  r.t.fQuiet.quiet = false;
  for (int i = 0; i < 6; ++i) r.fingers({{20, 30}});
  CHECK(r.t.fNative.downs == downs + 1 && nativeBalanced(r.t.fNative));
}

// The test script's pen goes the same way (TouchInject.h).
static void testInject()
{
  Rig r;
  auto play = [&](const char *text) {
    CHECK(injectParse(text, unsigned(strlen(text)), *r.t.fInjectNext) == 0);
    r.t.fInjectPending = true;
    r.t.playInject(r.t.mc);
  };
  // The scripted finger asks for the GPU's floor as a real one does: at its landing, not while it rests, again at the drag after the
  // pause and all through it, and not once it has stopped.
  boostMs.clear();
  const uint64_t start = gNow;
  play("300:800,534 800:1600,534 400:1600,534 40:");
  CHECK(r.t.fNative.downs == 1 && boostMs.size() > 3);
  if (boostMs.size() > 3) {
    CHECK(boostMs[0] - start < 40 && boostMs[1] - start >= 300 && boostMs[1] - start < 340);
    unsigned moving = 0;
    for (size_t i = 2; i < boostMs.size() && boostMs[i] - start <= 1200; ++i, ++moving)
      CHECK(boostMs[i] - boostMs[i - 1] >= 64 && boostMs[i] - boostMs[i - 1] < 120);
    CHECK(moving >= 9 && boostMs.size() - 2 - moving <= 1 && boostMs[1 + moving] - start >= 1050);   // then the lift alone
  }
  play("16:p800,534 16:p800,534,4000 16:p1600,534,4000 160:");
  std::vector<NXEventExt> e;
  const std::string k = r.kinds(&e);
  CHECK(k.front() == 'E' && k.back() == 'L' && k[k.size() - 2] == 'u' && k.find('d') != std::string::npos && k.find('?') == std::string::npos);
  CHECK(std::count(k.begin(), k.end(), 'd') == 1 && std::abs(asFloat(e.back().payload.location.x)) < 1e-6f);
  CHECK(std::abs(asFloat(e[e.size() - 2].payload.location.x) - 0.375f) < 0.001f);   // 1200, half way: the segment after it has no pen
  // A hand on the glass with the pen: no touch.
  const uint32_t downs = r.t.fNative.downs;
  play("80:p800,534;1500,1500 40:1500,1500");
  CHECK(r.t.fNative.downs == downs);
  // On a mute panel nothing opens and nothing asks.
  const unsigned before = contactBoosts;
  r.t.display = 0;
  r.pass(nullptr);
  play("80:800,534 200:1600,534 40:");
  CHECK(contactBoosts == before);
}

static void testVirtualTrackpadSwitch()
{
  Rig r;
  CHECK(r.t.touchMode() == kTouchModeDirect);
  CHECK(r.t.setTouchMode(2, "bad") == EINVAL);
  // No trackpad device: direct touch stays, and works.
  r.t.fMt = nullptr;
  CHECK(r.t.setTouchMode(kTouchModeTrackpad, "sysctl") == ENODEV && r.t.touchMode() == kTouchModeDirect && !r.t.fTouchModeSwitches);
  r.t.fMt = &r.t.mt;

  // A 4-finger double-tap on bare glass switches Direct Touch (0) -> Virtual Trackpad (1) and back.
  const auto doubleTap = [&r] {
    const std::vector<Peak> four = {{18, 12}, {18, 22}, {18, 34}, {18, 46}};
    for (int tap = 0; tap < 2; ++tap) {
      for (int i = 0; i < 6; ++i) r.fingers(four);
      for (int i = 0; i < 6; ++i) r.fingers({});
    }
  };
  doubleTap();
  CHECK(r.t.touchMode() == kTouchModeTrackpad && r.t.fTouchModeSwitches == 1);
  CHECK(r.t.fTouchModeMs && !strcmp(r.t.fTouchModeBy, "4-finger double-tap"));
  CHECK(r.t.properties[kTouchModeProperty] == kTouchModeTrackpad);
  doubleTap();
  CHECK(r.t.touchMode() == kTouchModeDirect && r.t.fTouchModeSwitches == 2 && r.t.properties[kTouchModeProperty] == kTouchModeDirect);
  CHECK(r.t.setTouchMode(kTouchModeTrackpad, "sysctl") == 0 && r.t.fTouchModeSwitches == 3 && !strcmp(r.t.fTouchModeBy, "sysctl"));

  // The screen locks: a touch screen, which no double-tap changes, and a finger is a touch there. Unlocked: the trackpad again. Each
  // change is told once, a second notice of the same state changes nothing (the kernel sends one for every change of the sessions).
  for (int i = 0; i < 6; ++i) r.fingers({});
  r.t.lockChanged(true);
  CHECK(r.t.touchMode() == kTouchModeDirect && r.t.properties[kTouchModeProperty] == kTouchModeDirect && !strcmp(r.t.fTouchModeBy, "screen locked"));
  const uint32_t lockedDowns = r.t.fNative.downs;
  doubleTap();
  r.t.lockChanged(true);
  CHECK(r.t.touchMode() == kTouchModeDirect && r.t.fTouchModeSwitches == 4 && r.t.fNative.downs == lockedDowns + 8);
  for (int i = 0; i < 6; ++i) r.fingers({{20, 30}});   // the unlocking finger is still down: cancelled, and no pointer moves with it
  const uint32_t sentLocked = r.t.fMtSent;
  r.t.lockChanged(false);
  CHECK(r.t.touchMode() == kTouchModeTrackpad && r.t.properties[kTouchModeProperty] == kTouchModeTrackpad && !strcmp(r.t.fTouchModeBy, "screen unlocked"));
  for (int i = 0; i < 6; ++i) r.fingers({{24, 30}});
  CHECK(r.t.fMtSent == sentLocked);
  for (int i = 0; i < 6; ++i) r.fingers({});
  r.t.lockChanged(false);
  CHECK(r.t.fTouchModeSwitches == 5);
  // A mode set meanwhile counts from the unlocking on; a touch screen before is one after.
  r.t.lockChanged(true);
  CHECK(r.t.setTouchMode(kTouchModeDirect, "sysctl") == 0 && r.t.touchMode() == kTouchModeDirect);
  r.t.lockChanged(false);
  CHECK(r.t.touchMode() == kTouchModeDirect && r.t.fTouchModeSwitches == 6);
  r.t.lockChanged(true);
  r.t.lockChanged(false);
  CHECK(r.t.touchMode() == kTouchModeDirect && r.t.fTouchModeSwitches == 6);
  doubleTap();
  CHECK(r.t.touchMode() == kTouchModeTrackpad && r.t.fTouchModeSwitches == 7);
  for (int i = 0; i < 50; ++i) r.fingers({});
  CHECK(nativeIdle(r.t.fNative) && nativeBalanced(r.t.fNative) && r.t.fTrackpad.idle());

  // A tap (W-444): nothing for macOS while it lasts, the GPU asked at its landing, then the click's two reports (pressed, up).
  const uint32_t tapBefore = r.t.fMtSent;
  const unsigned tapBoosts = contactBoosts;
  for (int i = 0; i < 12; ++i) r.fingers({{20, 30}});
  CHECK(!r.t.fTrackpad.idle() && r.t.fMtSent == tapBefore && contactBoosts == tapBoosts + 1);
  for (int i = 0; i < 6; ++i) r.fingers({});
  CHECK(r.t.fTrackpad.idle() && r.t.fMtSent == tapBefore + 2);
  // The line a problem report has of each contact (W-646): how far it went and its longest step; no position.
  CHECK(gLastNote.find("contact ") == 0 && gLastNote.find(" up after ") != std::string::npos && gLastNote.find("nodes), 0 px from where it came down, 0 px at most in one frame") != std::string::npos);
  CHECK(gLastNote.find(" at (") == std::string::npos);
  for (int i = 0; i < 50; ++i) r.fingers({});   // past the time in which the next touch would drag

  // 1-finger stroke and drag in Virtual Trackpad mode delivers to fMt without opening direct touch contacts,
  // and signals piano_gpu_contact_begin() at onset + 64 ms drag renewals (not on stationary holds or mode-switch cancels).
  const uint32_t directDowns = r.t.fNative.downs, mtBefore = r.t.fMtSent;
  const unsigned boostsBefore = contactBoosts;
  for (int i = 0; i < 12; ++i) r.fingers({{20, 30}});   // stationary after onset (~96 ms): may still be a tap
  CHECK(r.t.fNative.downs == directDowns && !r.t.fTrackpad.idle() && r.t.fMtSent == mtBefore);
  CHECK(contactBoosts == boostsBefore + 1);
  for (int i = 1; i <= 25; ++i) r.fingers({{20, uint16_t(30 + (i % 20))}});   // ~200 ms active drag
  CHECK(r.t.fMtSent > mtBefore);
  CHECK(contactBoosts >= boostsBefore + 3 && contactBoosts <= boostsBefore + 5);

  // Hot-switch back to Direct Touch via sysctl WHILE finger is held on glass:
  // must atomically finish trackpad contact (3-frame Lift/Gone/Empty) without a driver-cancel GPU boost, and wait for clear glass.
  const uint32_t mtMid = r.t.fMtSent;
  const unsigned boostsAtSwitch = contactBoosts;
  CHECK(r.t.setTouchMode(kTouchModeDirect, "sysctl") == 0);
  CHECK(contactBoosts == boostsAtSwitch);
  CHECK(r.t.touchMode() == kTouchModeDirect && r.t.fTrackpad.idle() && r.t.fMtSent == mtMid + 3);
  CHECK(r.t.fSwitchWaitClear);
  r.fingers({{20, 31}});   // leftover finger still on glass -> suppressed
  CHECK(r.t.fNative.downs == directDowns && nativeIdle(r.t.fNative));
  for (int i = 0; i < 6; ++i) r.fingers({});   // glass clears
  CHECK(!r.t.fSwitchWaitClear);
  for (int i = 0; i < 6; ++i) r.fingers({{20, 30}});   // next touch works in Direct Touch mode!
  CHECK(r.t.fNative.downs == directDowns + 1 && nativeOpen(r.t.fNative) == 1);
  for (int i = 0; i < 6; ++i) r.fingers({});
  CHECK(nativeIdle(r.t.fNative) && nativeBalanced(r.t.fNative));
}

// ------------------------------------------------------------------------------------------------ the panel's numbers from root
// PanelNumbers.h's form, written here a second time.
static void put(std::vector<uint8_t> &out, int32_t v) { for (int s = 0; s < 32; s += 8) out.push_back(uint8_t(uint32_t(v) >> s)); }
static std::vector<uint8_t> seal(std::vector<uint8_t> f)
{
  put(f, int32_t(numbersCrc(f.data(), f.size())));
  return f;
}
static std::vector<uint8_t> packed(const PanelNumbers &n)
{
  std::vector<uint8_t> f;
  for (char c : std::string("PianoTN1")) f.push_back(uint8_t(c));
  put(f, 1);
  put(f, n.hasPen || n.hasPro ? 988 : 448);
  put(f, n.fingers.projectVendorId);
  put(f, n.hasPen ? 1 : n.hasPro ? 2 : 0);
  for (int32_t v : n.fingers.rowMap) put(f, v);
  for (int32_t v : n.fingers.columnMap) put(f, v);
  for (int32_t v : {n.fingers.rowMaximum, n.fingers.columnMaximum, n.fingers.edgeBase, n.fingers.edgeSize, n.fingers.edgeGain}) put(f, v);
  if (n.hasPen || n.hasPro) {
    const stylus::PenCalibration &c = n.hasPen ? n.pen : n.pro;
    put(f, c.coordinate_resolution);
    for (int32_t v : c.mapping_40) put(f, v);
    for (int32_t v : c.mapping_60) put(f, v);
    for (int32_t v : c.coordinate_differences) put(f, v);
    for (int32_t v : c.tilt_angles) put(f, v);
    for (int32_t v : {int32_t(c.calibration_enabled), c.calibration_threshold, c.calibration_rate, c.tip_slope_40, c.tip_slope_60,
                      c.edge_40_left, c.edge_40_right, c.edge_60_left, c.edge_60_right, c.edge_limit_40_left, c.edge_limit_40_right,
                      c.edge_limit_60_left, c.edge_limit_60_right, c.up_threshold, c.ring_threshold, c.kalman_q_min, c.kalman_q_max,
                      c.kalman_lambda_min, c.kalman_lambda_max, c.first_lock_dis, c.stable_lock_dis, c.move_lock_dis}) put(f, v);
  }
  return seal(f);
}
// Made up: electrodes SHIFT pixels further than even ones, so that two deliveries can be told apart.
static PanelNumbers someNumbers(int shift, bool pen, int vendor)
{
  PanelNumbers n{};
  n.fingers = {true, {}, {}, 21360, 32000, 2700, 600, 4350, vendor, -1};
  for (int i = 0; i < 40; ++i) n.fingers.rowMap[i] = 27 + 53 * i + shift;
  for (int i = 0; i < 60; ++i) n.fingers.columnMap[i] = 25 + 53 * i + shift;
  if ((n.hasPen = pen)) {
    n.pen = pensynthetic::kCalibration;
    for (int32_t &v : n.pen.mapping_40) v += shift;
    for (int32_t &v : n.pen.mapping_60) v += shift;
  }
  return n;
}
static bool same(const PanelNumbers &a, const PanelNumbers &b) { return packed(a) == packed(b); }
static IOReturn deliver(PianoTouch &t, std::vector<uint8_t> bytes)
{
  OSData data{std::move(bytes)};
  OSDictionary d;
  d.all["PianoTouchNumbers"] = &data;
  return t.setProperties(&d);
}

static void testNumbersForm(const char *file)
{
  PanelNumbers n;
  for (bool pen : {true, false})
    for (int vendor : {kVendorBoe, kVendorCsot}) {
      const PanelNumbers want = someNumbers(1, pen, vendor);
      const auto f = packed(want);
      CHECK(f.size() == (pen ? kNumbersPenBytes : kNumbersBytes) && !readNumbers(f.data(), f.size(), n) && same(n, want) && n.hasPen == pen);
      // Cut or longer by any amount, and every single bit turned: not taken.
      for (size_t bytes = 0; bytes < f.size(); ++bytes) {
        const std::vector<uint8_t> cut(f.begin(), f.begin() + long(bytes));
        CHECK(readNumbers(cut.data(), cut.size(), n));
      }
      auto more = f;
      more.resize(f.size() + 4);
      CHECK(readNumbers(more.data(), more.size(), n));
      for (size_t bit = 0; bit < 8 * f.size(); ++bit) {
        auto turned = f;
        turned[bit / 8] ^= uint8_t(1u << bit % 8);
        CHECK(readNumbers(turned.data(), turned.size(), n));
      }
    }
  CHECK(readNumbers(nullptr, 0, n));
  // Whole, with a right checksum, and wrong.
  auto refused = [&](auto change) {
    PanelNumbers w = someNumbers();
    change(w);
    const auto f = packed(w);
    CHECK(readNumbers(f.data(), f.size(), n));
  };
  refused([](PanelNumbers &w) { w.fingers.projectVendorId = 5; });
  refused([](PanelNumbers &w) { w.fingers.rowMap[5] = w.fingers.rowMap[4]; });
  refused([](PanelNumbers &w) { w.fingers.rowMap[0] = -1; });
  refused([](PanelNumbers &w) { w.fingers.columnMap[59] = 3200; });
  refused([](PanelNumbers &w) { w.fingers.columnMap[59] = INT32_MAX; });
  refused([](PanelNumbers &w) { w.fingers.rowMaximum = 40000; });
  refused([](PanelNumbers &w) { w.fingers.edgeSize = 10680; });
  refused([](PanelNumbers &w) { w.fingers.edgeBase = 0; });
  refused([](PanelNumbers &w) { w.fingers.edgeGain = INT32_MAX; });
  refused([](PanelNumbers &w) { w.pen.mapping_40[39] = 2136; });
  refused([](PanelNumbers &w) { w.pen.mapping_60[7] = w.pen.mapping_60[6]; });
  refused([](PanelNumbers &w) { w.pen.coordinate_differences[0] = 1; });
  refused([](PanelNumbers &w) { w.pen.tilt_angles[2] = w.pen.tilt_angles[1]; });
  refused([](PanelNumbers &w) { w.pen.tip_slope_60 = 16; });
  refused([](PanelNumbers &w) { w.pen.calibration_threshold = -1; });
  refused([](PanelNumbers &w) { w.pen.calibration_rate = 0; });
  refused([](PanelNumbers &w) { w.pen.coordinate_resolution = 1001; });
  refused([](PanelNumbers &w) { w.pen.kalman_q_min = 0; });
  refused([](PanelNumbers &w) { w.pen.edge_40_left = INT32_MIN; });
  // Any word anything: what is accepted all the same must do no harm to the decoder and the solver (UBSan).
  pensynthetic::Random random{0x5eed5eed};
  unsigned accepted = 0;
  for (int i = 0; i < 4000; ++i) {
    auto f = packed(someNumbers());
    f.resize(f.size() - 4);
    const size_t at = 4 * size_t(4 + random.upTo(int(f.size() / 4) - 4));
    const uint32_t v = random.upTo(2) ? random.next() : uint32_t(random.upTo(4000) - 500);
    for (int b = 0; b < 4; ++b) f[at + size_t(b)] = uint8_t(v >> 8 * b);
    f = seal(f);
    if (readNumbers(f.data(), f.size(), n)) continue;
    ++accepted;
    stylus::PenInput pen{n.pen};
    for (int k = 0; k < 3; ++k) {
      const Planes planes = pensynthetic::pen(random.upTo(2136), random.upTo(3200), 20, 30, 4000, 2500, 20, random);
      const auto burst = penfixture::stylusFrame(0, &planes);
      stylus::StylusFrameInfo info;
      CHECK(stylus::parseStylusFrame(burst.data() + kTransportBytes, burst.size() - kTransportBytes, info));
      pen.frame(burst.data() + kTransportBytes, info, {1, 100}, 0, 1, {false, true}, 0, 500, [](const stylus::PenEvent &) {});
    }
  }
  CHECK(accepted > 200);
  // The file the generator and the installer write (run-pen-delivery-host.sh has it made): the same form, the pen's numbers in order.
  if (file) {
    std::ifstream in(file, std::ios::binary);
    const std::vector<uint8_t> f((std::istreambuf_iterator<char>(in)), {});
    const char *why = readNumbers(f.data(), f.size(), n);
    CHECK(!why && packed(n) == f && n.hasPen);
    CHECK(n.fingers.rowMap[1] == 79 && n.fingers.columnMap[59] == 3154 && n.fingers.edgeGain == 4350 && n.fingers.invertY == -1);
    CHECK(n.pen.coordinate_resolution == 3 && n.pen.calibration_enabled && n.pen.calibration_threshold == 9 && n.pen.edge_40_left == -5 &&
          n.pen.edge_40_right == 14 && n.pen.up_threshold == 21 && n.pen.move_lock_dis == 29);
  }
}

// The driver of our packages and then root's delivery: the pen connected before it writes after it, and the fingers land on the electrodes
// as they are, with the axes as they were.
static void testNumbersDelivered()
{
  gRoot = false;
  Rig r(true, false);
  r.t.mc.flipY = r.t.fMatrix->cfg.flipY = true;   // as serve() has it on both panels
  r.t.fPenPanel = {false, true};
  SInt32 score = 0;
  CHECK(r.pen.probe(&r.interface, &score) == &r.pen && r.pen.start(&r.interface));   // taken from macOS's keyboard driver all the same
  for (int i = 0; i < 3; ++i) r.pass(nullptr);
  CHECK(!r.t.fPenService && r.t.panel.commands.empty() && !r.t.properties.count(kPenScanProperty));
  r.at(1068, 1600);
  CHECK(r.kinds().empty());
  auto place = [&](unsigned row, unsigned col) {
    for (int i = 0; i < 4; ++i) r.fingers({{row, col}});
    CHECK(r.t.fMatrix->pointCount == 1);
    const std::pair<int, int> at{r.t.fMatrix->points[0].x, r.t.fMatrix->points[0].y};
    for (int i = 0; i < 6; ++i) r.fingers({});
    return at;
  };
  const Peak spots[] = {{1, 1}, {1, 58}, {38, 1}, {38, 58}, {20, 30}};
  std::vector<std::pair<int, int>> linear;
  for (const Peak &s : spots) linear.push_back(place(s.row, s.col));
  CHECK(!r.t.fMatrix->calibrated);

  const PanelNumbers first = someNumbers(), second = someNumbers(3);
  CHECK(deliver(r.t, packed(first)) == kIOReturnNotPrivileged && !r.t.fNumbersNext);   // the console user is not root
  gRoot = true;
  OSDictionary odd;
  OSBoolean notData{true};
  odd.all["PianoTouchNumbers"] = &notData;
  CHECK(r.t.setProperties(&odd) == kIOReturnBadArgument);
  auto damaged = packed(first);
  damaged[100] ^= 4;
  CHECK(deliver(r.t, damaged) == kIOReturnBadArgument && gLastNote.find("checksum") != std::string::npos);
  CHECK(deliver(r.t, packed(someNumbers(0, true, kVendorCsot))) == kIOReturnSuccess);   // the other panel's
  r.pass(nullptr);
  CHECK(!r.t.fNumbersNext && !r.t.mc.cal && !r.t.fPenService && gLastNote.find("CSOT panel, this one is BOE") != std::string::npos);

  // With a finger down nothing changes until it is gone; what root sent last is what is taken.
  for (int i = 0; i < 4; ++i) r.fingers({{20, 30}});
  const unsigned wakes = r.t.wakes;
  CHECK(deliver(r.t, packed(second)) == kIOReturnSuccess && deliver(r.t, packed(first)) == kIOReturnSuccess && r.t.wakes == wakes + 2);
  r.fingers({{20, 30}});
  CHECK(r.t.fNumbersNext && !r.t.fMatrix->calibrated);
  for (int i = 0; i < 6; ++i) r.fingers({});
  CHECK(!r.t.fNumbersNext && r.t.fMatrix->calibrated && r.t.mc.cal == &r.t.fNumbers->fingers && same(*r.t.fNumbers, first));
  CHECK(r.t.fPenService && r.t.fPenScan.applied && r.t.panel.scanning && r.t.panel.model == 1 && r.inUse());
  for (size_t i = 0; i < linear.size(); ++i) {
    const auto [x, y] = place(spots[i].row, spots[i].col);
    const Calibration &c = first.fingers;
    CHECK(std::abs(x - linear[i].first) <= 40 && std::abs(y - linear[i].second) <= 40);   // some pixels, never the other side
    if (spots[i].row == 20) CHECK(std::abs(x - c.columnMap[30]) <= 1 && std::abs(y - (2135 - c.rowMap[20])) <= 1);
  }
  r.stroke();
  // Delivered or built in: the same pen in the same place, between two electrodes.
  std::vector<NXEventExt> late, builtIn;
  Rig other(true, false), whole;
  CHECK(deliver(other.t, packed(first)) == kIOReturnSuccess);
  for (Rig *one : {&other, &whole}) {
    gPenTouch = &one->t;
    one->connect();
    for (int i = 0; i < 6; ++i) one->at(1083, 1622, 20, 30);
    one->kinds(one == &other ? &late : &builtIn);
  }
  CHECK(late.size() == 7 && builtIn.size() == 7);
  for (size_t i = 0; i < late.size(); ++i)
    CHECK(late[i].payload.location.x == builtIn[i].payload.location.x && late[i].payload.location.y == builtIn[i].payload.location.y);
  gPenTouch = &r.t;
  // A second delivery while the pen writes waits until it has left; it is then used, by the same service.
  PianoPenService *const service = r.t.fPenService;
  CHECK(deliver(r.t, packed(second)) == kIOReturnSuccess);
  r.at(1068, 1600);
  CHECK(r.t.fNumbersNext && same(*r.t.fNumbers, first));
  r.empty();
  r.pass(nullptr);
  CHECK(!r.t.fNumbersNext && same(*r.t.fNumbers, second) && r.t.fPenService == service);
  r.kinds();
  r.stroke();
  r.empty();
  r.kinds();
  // Fingers only: the pen keeps what it has.
  CHECK(deliver(r.t, packed(someNumbers(1, false))) == kIOReturnSuccess);
  r.pass(nullptr);
  CHECK(r.t.fNumbers->hasPen && r.t.fNumbers->pen.mapping_40[0] == second.pen.mapping_40[0] && r.t.fNumbers->fingers.rowMap[0] == 28);
  // Sent while the display is off: taken then, and there after the controller was loaded again.
  r.t.display = 0;
  r.pass(nullptr);
  CHECK(deliver(r.t, packed(first)) == kIOReturnSuccess);
  r.pass(nullptr);
  r.t.panel.scanning = r.t.panel.keeps = false;
  r.t.display = 1;
  r.pass(nullptr);
  for (unsigned i = 0; i < kProbeFrames + kRefFrames; ++i) r.fingers({});
  CHECK(r.t.downloads == 1 && r.t.fMatrix->calibrated && same(*r.t.fNumbers, first) && r.t.mc.flipY && r.t.fMatrix->cfg.flipY);
  const auto [x, y] = place(20, 30);
  CHECK(std::abs(x - first.fingers.columnMap[30]) <= 1 && std::abs(y - (2135 - first.fingers.rowMap[20])) <= 1);
  r.stroke();
  gRoot = false;
}

// Root's process against the frame thread (run-pen-delivery-host.sh builds this with ThreadSanitizer too): whatever the order, the thread
// has one delivery whole, and every block is freed.
static void testNumbersRace()
{
  const int before = gBlocks;
  {
    Rig r(true, false);
    gRoot = true;
    gNotes = false;
    const PanelNumbers a = someNumbers(), b = someNumbers(3);
    std::atomic<bool> done{false};
    std::atomic<unsigned> sent{0};
    auto root = [&](unsigned from) {
      const auto fa = packed(a), fb = packed(b), broken = std::vector<uint8_t>(fa.begin(), fa.end() - 8);
      for (unsigned i = from; i < 3000; ++i) {
        const IOReturn want = i % 5 == 4 ? kIOReturnBadArgument : kIOReturnSuccess;
        sent += deliver(r.t, i % 5 == 4 ? broken : i & 1 ? fa : fb) == want;
      }
    };
    std::thread one(root, 0u), two(root, 1u), both([&] { one.join(); two.join(); done = true; });
    unsigned taken = 0, torn = 0, n = 0;
    bool last = false;
    do {
      last = done;
      const bool had = r.t.fNumbers;
      if (n++ % 3) r.fingers({}); else r.pass(nullptr);
      taken += r.t.fNumbers && !had;
      torn += r.t.fNumbers && !same(*r.t.fNumbers, a) && !same(*r.t.fNumbers, b);
    } while (!last);
    both.join();
    r.pass(nullptr);
    gNotes = true;
    CHECK(sent == 5999 && taken == 1 && !torn && !r.t.fNumbersNext && r.t.fMatrix->calibrated);
    gRoot = false;
  }
  CHECK(gBlocks == before);
}

int main(int argc, char **argv)
{
  if (argc > 1 && !strcmp(argv[1], "race")) {
    testNumbersRace();
    printf("pen_delivery_host race: %u checks, %u failures\n", checks, failures);
    return failures != 0;
  }
  testNumbersForm(argc > 1 ? argv[1] : nullptr);
  testNumbersDelivered();
  testNumbersRace();
  testConnection();
  testOtherPens();
  testProNumbers();
  testAllowed();
  testHover();
  testStroke();
  testIdOnly();
  testLostContact();
  testLateForces();
  testLiftTimes();
  testLidAndWake();
  testRecovery();
  testNotTaken();
  testRotate();
  testPalm();
  testInject();
  testVirtualTrackpadSwitch();
  printf("pen_delivery_host: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
