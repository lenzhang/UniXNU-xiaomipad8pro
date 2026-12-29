// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Host test of the HID report delivery points that tell IOHIDSystem the user is active (package/include/PianoHidActivity.h,
// ledger 25): PianoTouch.cpp sendNative (the native touch screen), PianoKeyboard.cpp send (the cover's keys and its trackpad's
// pointer reports), PianoKeyboard.cpp sendMt (the cover trackpad's multitouch frames) and PianoDwc3.cpp hidSend (the debug-HID
// pointer). Each is the kext's own function: hid_delivery_sources.py takes it out of its source by name and this file compiles it
// over a model of what it calls (the whole source needs the kernel's headers): a device whose handleReport answers as told, the
// clock, a counting tickle. The model's device holds the real limiter the kext's device holds; a multitouch frame and its builder
// are the kexts' own (Wn8030Piano.h, MtHid.h).
//   a report macOS took tickles once: the device is the sender, the type NX_NULLEVENT;
//   the touch screen and the cover's multitouch device report resting fingers too: only a finger that lands, lifts or moves tickles, a
//   resting one never does, and neither does a cancel or a release of the driver's own (W-186; the touch screen's through its own
//   router and delivery, TouchNative.h);
//   a report macOS refused, a missing device or a report that could not be built never tickles;
//   a second report inside 100 ms does not tickle, one after it does; another device's report follows its own gap;
//   the cover trackpad's multitouch frames count through the multitouch device, whose limiter is its own beside the pointer's;
//   at PianoKeyboard's power changes (its own applyCover and releaseAll, over its own CoverPower, Pointer, Keys and KeyWatch) the
//   reports releaseAll makes are delivered to macOS and never tickle; a report the cover sent meanwhile still does.
// Built by run-hid-activity-host.sh with the PIANO_HID_DELIVERY_* paths; not standalone (scripts/ci/self-tests.skip).
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <cstring>
#include <initializer_list>
#include <utility>
#include "PianoHidActivity.h"
#include "HidDescriptors.h"
#include "Wn8030Piano.h"
#include "CoverPower.h"
#include "TrackpadDelivery.h"
#include "../../PianoTouch/TouchNative.h"
#include "../../PianoBacklight/PianoBacklightClient.h"

static int failures;
#define CHECK(c) do { if (!(c)) { ++failures; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

// -------------------------------------------------------------------------------------------------------------------- the model
typedef int IOReturn;
// IOReturn.h: iokit_common_err(code) is sys_iokit (0xe0000000) or the code.
constexpr IOReturn iokitCommonErr(unsigned code) { return static_cast<IOReturn>(0xe0000000u | code); }
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnNoMemory = iokitCommonErr(0x2bd), kIOReturnOffline = iokitCommonErr(0x2d7),
                     kIOReturnNotReady = iokitCommonErr(0x2d8), kIOReturnUnsupported = iokitCommonErr(0x2c7);
const int kIODirectionNone = 0;

static uint64_t gNowNs = 3600000000000ull;   // the clock: an hour up, moved by the tests
static unsigned gTickles;                    // what the model's IOHIDSystem was told
static void *gLastSender;                    // the last tickle's device
static int32_t gLastType;                    // ... and its type
static uint64_t clockNs() { return gNowNs; }
static void countTickle(int32_t type, void *sender) { ++gTickles; gLastType = type; gLastSender = sender; }
static void advance(unsigned ms) { gNowNs += uint64_t(ms) * 1000000ull; }
static uint64_t gNowMs = 5000;   // the kexts' own millisecond clock (nowMs), which stamps a frame; it moves with the nanosecond one
static void advanceMs(unsigned ms)
{
  advance(ms);
  gNowMs += ms;
}

static bool gNoMemory;                       // withBytes answers null: the report is not built
static unsigned gReportLength;               // the bytes of the report last built
struct IOBufferMemoryDescriptor {
  unsigned length;
  uint8_t storage[pianotouch::kScreenReportBytes] = {};
  void *getBytesNoCopy() { return storage; }
  static IOBufferMemoryDescriptor *withBytes(const void *, unsigned length, int)
  {
    if (gNoMemory) return nullptr;
    static IOBufferMemoryDescriptor report;
    report.length = length;
    gReportLength = length;
    return &report;
  }
  void release() {}
};
#define OSSafeReleaseNULL(x) do { if (x) (x)->release(); (x) = nullptr; } while (0)

// A virtual IOHIDDevice as the three functions see it: the kext's device class with its activity limiter, and handleReport.
struct FakeHid {
  pianohid::UserActivity fActivity{countTickle, clockNs};
  pianohid::ContactActivity<10> fContacts;   // the contacts of a device that reports them all (the kexts size theirs)
  IOReturn answer = kIOReturnSuccess;        // what handleReport returns
  unsigned reports = 0;                      // how many reports it had
  IOReturn handleReport(IOBufferMemoryDescriptor *) { ++reports; return answer; }
};

// What else the three functions call: the input boost's event, the GPU boost's, the notes (not looked at here).
namespace pianoperf { enum Source : uint32_t { kTouch = 1, kKeyboard = 2, kPointer = 3, kButtons = 4 }; }
static struct { unsigned calls; void notify(uint32_t) { ++calls; } } gPerfInput;
static struct { unsigned calls; void note() { ++calls; } } gGpuBoost;
static unsigned gDisplayInputs;
extern "C" void piano_dpu_display_input(void) { ++gDisplayInputs; }
template <class... A> static void note(const char *, A...) {}

// ----------------------------------------------------------------------------------------------------------------- PianoTouch.cpp
namespace touch {
using namespace pianotouch;   // as the kext's source has it
using PianoTouchScreen = FakeHid;
struct PianoTouch {
  PianoTouchScreen *fScreen = nullptr;
  IOBufferMemoryDescriptor reserved{};
  IOBufferMemoryDescriptor *fReport = &reserved;
  uint32_t fNativeDropped = 0, fNativeSent = 0, fNativeErrors = 0;
  bool sendNative(const uint8_t *bytes, const NativeSource &source);
};
#include PIANO_HID_DELIVERY_TOUCH
}  // namespace touch

// ------------------------------------------------------------------------------------------------------------- PianoKeyboard.cpp
using namespace pianokeyboard;   // as the kext's source has it: send's parameter is Kind, unqualified
using PianoKeyboardHID = FakeHid;
using PianoKeyboardMT = FakeHid;   // the cover trackpad's multitouch device (piano-keyboard-mt=1): a second device beside the pointer's
// What the unblank does for input: the MCU's pending frames drained and dispatched, so the key that woke it reaches macOS by send.
// A test's stand-in for readFrame and dispatch, which need the bus.
static void (*gDrained)(struct PianoKeyboard &) = nullptr;
// The pointer as the kext configures it under piano-keyboard-mt=1 (the default): two or more counted fingers are the multitouch device's.
static pianokeyboard::PointerConfig pointerSettings()
{
  pianokeyboard::PointerConfig c;
  c.mt = true;
  return c;
}
struct PianoKeyboard {
  PianoKeyboardHID *fHid[2] = {nullptr, nullptr};
  PianoKeyboardMT *fMtHid = nullptr;
  uint64_t fMtEpochMs = 0, fLastTouchMs = 0;
  MtFrameClock fMtClock{};
  uint64_t mtElapsedMs(uint64_t now) const { return now > fMtEpochMs ? now - fMtEpochMs : 0; }
  uint32_t fSent = 0, fSendErrors = 0, fMtSent = 0, fMtErrors = 0;
  // applyCover's and releaseAll's: the kext's own CoverPower, Pointer, Keys and KeyWatch. The MCU's blank and unblank are counted
  // here (no I2C in this model); an unblank drains what the test says the MCU had pending.
  Pointer fPointer{pointerSettings()};
  Keys fKeyFilter;
  TrackpadDelivery fDelivery;
  pianobacklight::KeyWatch fBrightness;
  uint8_t fLastKeys[kKeyboardBytes] = {kIdKeyboard};
  CoverPower fCover;
  unsigned blanks = 0, unblanks = 0;
  uint64_t nowMs() const { return gNowMs; }
  void blank(const char *) { ++blanks; }
  void unblank(const char *, bool retry = false)
  {
    ++unblanks;
    if (!retry && gDrained) gDrained(*this);
  }
  IOReturn send(pianokeyboard::Kind kind, const uint8_t *bytes, unsigned length,
                pianokeyboard::Origin origin = pianokeyboard::Origin::cover);
  void sendMt(const pianokeyboard::CoverMtFrame &frame, uint64_t now, pianokeyboard::Origin origin = pianokeyboard::Origin::cover);
  void releaseAll();
  void releaseTouch();
  void releaseMt();
  void applyCover(CoverPower::Step step, const char *why);
};
#include PIANO_HID_DELIVERY_KEYBOARD
#include PIANO_HID_DELIVERY_KEYBOARD_MT
#include PIANO_HID_DELIVERY_APPLY_COVER
#include PIANO_HID_DELIVERY_RELEASE_ALL

// --------------------------------------------------------------------------------------------------------------- PianoDwc3.cpp
using PianoUsbHID = FakeHid;
static PianoUsbHID *gHidDevice[2] = {nullptr, nullptr};
static const char *const kHidProducts[2] = {"Piano USB Keyboard", "Piano USB Pointer"};
static struct { uint32_t sendErrors = 0; } gHid;
static void noteLater(const char *) {}
#include PIANO_HID_DELIVERY_DWC3

// --------------------------------------------------------------------------------------------------------------------- the tests
// Each case starts with nothing tickled and the clock an hour up.
static void reset()
{
  gNowNs = 3600000000000ull;
  gTickles = 0;
  gDisplayInputs = 0;
  gLastSender = nullptr;
  gLastType = -1;
}

// The touch screen as PianoTouch's frame thread runs it: TouchNative.h's router, its delivery, the kext's own sendNative. Contacts are
// {track, palm, desktop x, y, panel x, y}; a frame every 8 ms, as the panel's and the injection's.
struct TouchRig {
  static constexpr int32_t kW = pianotouch::kPanelW, kH = pianotouch::kPanelH;
  touch::PianoTouch driver;
  FakeHid screen;
  pianotouch::NativeRouter router;
  pianotouch::NativeDelivery delivery;
  TouchRig() { driver.fScreen = &screen; }
  void deliver(const pianotouch::NativeOut &o)
  {
    delivery.submit(o, [&](const uint8_t *bytes, const pianotouch::NativeSource &source) { return driver.sendNative(bytes, source); });
  }
  static pianotouch::NativeContact at(uint8_t track, int32_t x, int32_t y, bool palm = false) { return {track, palm, x, y, x, y}; }
  // How many tickles this frame gave.
  unsigned frame(std::initializer_list<pianotouch::NativeContact> c)
  {
    advance(8);
    const unsigned before = gTickles;
    pianotouch::NativeOut o;
    pianotouch::nativeUpdate(router, c.begin(), unsigned(c.size()), kW, kH, kW, kH, o);
    deliver(o);
    return gTickles - before;
  }
  unsigned cancel()
  {
    const unsigned before = gTickles;
    pianotouch::NativeOut o;
    pianotouch::nativeCancel(router, o);
    deliver(o);
    return gTickles - before;
  }
};

static void touchScreen()
{
  using namespace pianotouch;
  reset();
  const NativeSource finger{NativeOrigin::finger, screenScale(kActivityMovePx, kPanelW), screenScale(kActivityMovePx, kPanelH)};
  const auto touching = [](int32_t x, int32_t y, uint8_t (&report)[kScreenReportBytes]) {
    ScreenSlot slots[kScreenSlots] = {};
    slots[0] = {uint8_t(kSlotTip | kSlotInRange | kSlotValid), 1, screenScale(x, kPanelW), screenScale(y, kPanelH)};
    screenReport(slots, report);
  };
  touch::PianoTouch driver;
  uint8_t report[kScreenReportBytes] = {};
  touching(100, 500, report);
  // no screen published: nothing delivered, nothing tickled
  CHECK(driver.sendNative(report, finger) == false && gTickles == 0 && driver.fNativeSent == 0);
  FakeHid screen;
  driver.fScreen = &screen;
  // macOS took the landing: once, the screen as the sender, NX_NULLEVENT as the type; the counters as before
  CHECK(driver.sendNative(report, finger) == true);
  CHECK(gTickles == 1 && gLastSender == &screen && gLastType == 0);
  CHECK(screen.reports == 1 && driver.fNativeSent == 1 && driver.fNativeDropped == 0 && driver.fNativeErrors == 0);
  // a drag at 250 Hz, 20 px a frame: the frames at 4 ms ... 96 ms do not tickle again
  for (unsigned i = 1; i < 25; ++i) {
    advance(4);
    touching(100 + int32_t(i) * 20, 500, report);
    CHECK(driver.sendNative(report, finger) == true);
  }
  CHECK(screen.reports == 25 && gTickles == 1);
  // the frame at 100 ms does
  advance(4);
  touching(600, 500, report);
  CHECK(driver.sendNative(report, finger) == true && gTickles == 2);
  // macOS has the screen offline: dropped and counted as an error, never a tickle, however long since the last
  screen.answer = kIOReturnOffline;
  advance(1000);
  touching(800, 500, report);
  CHECK(driver.sendNative(report, finger) == false);
  CHECK(gTickles == 2 && driver.fNativeDropped == 1 && driver.fNativeErrors == 1);
  // another refusal
  screen.answer = kIOReturnNotReady;
  CHECK(driver.sendNative(report, finger) == false && gTickles == 2 && driver.fNativeDropped == 1 && driver.fNativeErrors == 2);
  // The descriptor was reserved at open. Even when a fresh allocation
  // would fail, the next accepted movement still reaches the screen.
  screen.answer = kIOReturnSuccess;
  gNoMemory = true;
  CHECK(driver.sendNative(report, finger) && gTickles == 3 && screen.reports == 29 && driver.fNativeErrors == 2);
  CHECK(!memcmp(driver.reserved.storage, report, sizeof report) && gLastSender == &screen);
  gNoMemory = false;
}

// W-186: what a finger does on the glass counts, a finger that rests does not, and nothing the driver does.
static void touchScreenActivity()
{
  using namespace pianotouch;
  constexpr int32_t kMove = kActivityMovePx;
  // A finger resting for ten minutes with a wobble inside the threshold (the widest hold recorded ended 52 px away): its landing, no
  // more, though macOS has a report of every frame. Then the lift: one.
  {
    reset();
    TouchRig rig;
    CHECK(rig.frame({rig.at(1, 1000, 1000)}) == 1);
    unsigned tickles = 0;
    for (unsigned i = 0; i < 75000; ++i) tickles += rig.frame({rig.at(1, 1000 + int32_t(i * 7 % 105) - 52, 1000 - int32_t(i * 11 % 105) + 52)});
    CHECK(tickles == 0 && rig.screen.reports == 75001);
    CHECK(rig.frame({}) == 1 && rig.frame({}) == 0 && rig.screen.reports == 75002);
  }
  // Either axis, either way: one pixel short of the threshold nothing, at it one; and from there it counts anew.
  for (const auto &[dx, dy] : {std::pair{1, 0}, {-1, 0}, {0, 1}, {0, -1}}) {
    reset();
    TouchRig rig;
    rig.frame({rig.at(1, 1000, 1000)});
    advance(1000);
    CHECK(rig.frame({rig.at(1, 1000 + dx * (kMove - 2), 1000 + dy * (kMove - 2))}) == 0);
    CHECK(rig.frame({rig.at(1, 1000 + dx * (kMove + 1), 1000 + dy * (kMove + 1))}) == 1);
    advance(1000);
    CHECK(rig.frame({rig.at(1, 1000 + dx * (2 * kMove - 1), 1000 + dy * (2 * kMove - 1))}) == 0);
    CHECK(rig.frame({rig.at(1, 1000 + dx * (2 * kMove + 2), 1000 + dy * (2 * kMove + 2))}) == 1);
  }
  // A slow drag: one pixel every 10 frames (12.5 px/s), 640 px in 51 s. No frame moves far, the way adds up: a tickle per threshold.
  {
    reset();
    TouchRig rig;
    rig.frame({rig.at(1, 1000, 1000)});
    unsigned tickles = 0;
    for (int32_t i = 1; i <= 6400; ++i) tickles += rig.frame({rig.at(1, 1000 + i / 10, 1000)});
    CHECK(tickles >= 640 / (kMove + 1) && tickles <= 640 / kMove);
    // it stops: nothing more
    tickles = 0;
    for (unsigned i = 0; i < 1000; ++i) tickles += rig.frame({rig.at(1, 1640, 1000)});
    CHECK(tickles == 0);
  }
  // A movement inside the limiter's 100 ms stays owed: a finger that lands, goes 200 px in one frame and rests tickles once more, at
  // the end of the gap, and then never.
  {
    reset();
    TouchRig rig;
    CHECK(rig.frame({rig.at(1, 1000, 1000)}) == 1);
    unsigned tickles = 0, at = 0;
    for (unsigned i = 1; i <= 200; ++i)
      if (rig.frame({rig.at(1, 1200, 1000)})) { ++tickles; at = i; }
    CHECK(tickles == 1 && at == 13);   // 104 ms
  }
  // Out and back inside that gap: owed all the same, once.
  {
    reset();
    TouchRig rig;
    CHECK(rig.frame({rig.at(1, 1000, 1000)}) == 1 && rig.frame({rig.at(1, 1200, 1000)}) == 0);
    unsigned tickles = 0;
    for (unsigned i = 0; i < 200; ++i) tickles += rig.frame({rig.at(1, 1000, 1000)});
    CHECK(tickles == 1);
  }
  // A lift macOS refused, and its retry with it for a while: the finger that lands next at the same place is a new one.
  {
    reset();
    TouchRig rig;
    rig.frame({rig.at(1, 500, 500)});
    advance(5000);
    rig.screen.answer = kIOReturnOffline;
    CHECK(rig.frame({}) == 0 && rig.frame({}) == 0);
    rig.screen.answer = kIOReturnSuccess;
    CHECK(rig.frame({rig.at(2, 500, 500)}) == 1);
  }
  // Two fingers, one resting, one moving: the moving one's movement counts, the resting one adds nothing; when the mover rests too,
  // nothing; its lift counts and leaves the resting one silent.
  {
    reset();
    TouchRig rig;
    CHECK(rig.frame({rig.at(1, 500, 500)}) == 1);
    advance(1000);
    CHECK(rig.frame({rig.at(1, 500, 500), rig.at(2, 1000, 1000)}) == 1);
    unsigned tickles = 0;
    for (int32_t i = 1; i <= 500; ++i) tickles += rig.frame({rig.at(1, 500 + i % 3, 500), rig.at(2, 1000 + 2 * i, 1000)});
    CHECK(tickles == 1000 / (kMove + 2) || tickles == 1000 / kMove);
    tickles = 0;
    for (unsigned i = 0; i < 500; ++i) tickles += rig.frame({rig.at(1, 500, 500), rig.at(2, 2000, 1000)});
    CHECK(tickles == 0);
    CHECK(rig.frame({rig.at(1, 500, 500)}) == 1);
    for (unsigned i = 0; i < 500; ++i) tickles += rig.frame({rig.at(1, 500, 500)});
    CHECK(tickles == 0);
  }
  // The driver's own cancel (the display off, a system sleep, frames lost) with two fingers down, seconds after the last tickle: two
  // reports delivered, none counted; and a finger that lands afterwards is a new one.
  {
    reset();
    TouchRig rig;
    rig.frame({rig.at(1, 500, 500), rig.at(2, 1000, 1000)});
    advance(5000);
    const unsigned reports = rig.screen.reports;
    CHECK(rig.cancel() == 0 && rig.screen.reports == reports + 2);
    advance(5000);
    CHECK(rig.frame({rig.at(3, 500, 500)}) == 1);
    // a finger that turns palm: the router cancels every touch, nobody did anything
    advance(5000);
    CHECK(rig.frame({rig.at(3, 500, 500, true)}) == 0 && rig.screen.reports == reports + 5);
  }
  // The touch-sleep row (two fingers held from an injected script; the display goes off 2.5 s later): of its 313 frames only the
  // first tickles, so none falls between the sleep request and the cancel, and the cancel is none.
  {
    reset();
    TouchRig rig;
    unsigned later = 0;
    CHECK(rig.frame({rig.at(1, 1400, 1068), rig.at(2, 1800, 1068)}) == 1);
    for (unsigned i = 1; i < 313; ++i) later += rig.frame({rig.at(1, 1400, 1068), rig.at(2, 1800, 1068)});
    CHECK(later == 0 && rig.cancel() == 0 && gTickles == 1);
  }
  // A cancel macOS refused is given again by NativeDelivery as a release: the driver's too.
  {
    reset();
    TouchRig rig;
    rig.frame({rig.at(1, 500, 500)});
    advance(5000);
    rig.screen.answer = kIOReturnOffline;
    CHECK(rig.cancel() == 0 && rig.delivery.retry);
    rig.screen.answer = kIOReturnSuccess;
    CHECK(rig.frame({}) == 0 && !rig.delivery.retry && gTickles == 1);
  }
}

static void coverKeyboard()
{
  using pianokeyboard::Kind;
  reset();
  PianoKeyboard driver;
  const uint8_t report[8] = {}, pointer[7] = {};
  // no device published: not ready, nothing tickled
  CHECK(driver.send(Kind::keyboard, report, sizeof report) == kIOReturnNotReady && gTickles == 0);
  PianoKeyboardHID keys, pad;
  driver.fHid[0] = &keys;
  driver.fHid[1] = &pad;
  // a key macOS took: once, the keyboard device as the sender
  CHECK(driver.send(Kind::keyboard, report, sizeof report) == kIOReturnSuccess);
  CHECK(gTickles == 1 && gLastSender == &keys && gLastType == 0 && keys.reports == 1 && driver.fSendErrors == 0);
  // the cover trackpad's report 8 ms later: its own device and its own gap, so it tickles too
  advance(8);
  CHECK(driver.send(Kind::touchpad, pointer, sizeof pointer) == kIOReturnSuccess);
  CHECK(gTickles == 2 && gLastSender == &pad && pad.reports == 1);
  // a roll of keys and a trackpad stream (8 ms apart, through 88 ms): no more tickles
  for (unsigned i = 0; i < 10; ++i) {
    advance(8);
    driver.send(Kind::keyboard, report, sizeof report);
    driver.send(Kind::touchpad, pointer, sizeof pointer);
  }
  CHECK(keys.reports == 11 && pad.reports == 11 && gTickles == 2 && driver.fSent == 22);
  // at 100 ms the keyboard's gap is over (it tickled at 0), the trackpad's is not (8 ms): the key tickles, the trackpad does not
  advance(12);
  driver.send(Kind::keyboard, report, sizeof report);
  driver.send(Kind::touchpad, pointer, sizeof pointer);
  CHECK(gTickles == 3 && gLastSender == &keys && keys.reports == 12 && pad.reports == 12);
  // at 108 ms the trackpad's is
  advance(8);
  driver.send(Kind::touchpad, pointer, sizeof pointer);
  CHECK(gTickles == 4 && gLastSender == &pad && pad.reports == 13);
  // macOS refused a key and a trackpad report: neither tickles
  keys.answer = kIOReturnUnsupported;
  pad.answer = kIOReturnUnsupported;
  advance(1000);
  CHECK(driver.send(Kind::keyboard, report, sizeof report) == kIOReturnUnsupported);
  CHECK(driver.send(Kind::touchpad, pointer, sizeof pointer) == kIOReturnUnsupported);
  CHECK(gTickles == 4 && driver.fSendErrors == 2 && keys.reports == 13 && pad.reports == 14);
  // the report could not be built: handleReport is never reached
  keys.answer = kIOReturnSuccess;
  gNoMemory = true;
  CHECK(driver.send(Kind::keyboard, report, sizeof report) == kIOReturnNoMemory && gTickles == 4 && keys.reports == 13);
  gNoMemory = false;
  CHECK(driver.send(Kind::keyboard, report, sizeof report) == kIOReturnSuccess && gTickles == 5 && gLastSender == &keys);
  // every send that reached a device counted as sent, whatever macOS answered: 2 + 20 + 2 + 1 + 2 + 1 + 1
  CHECK(driver.fSent == 29 && driver.fSendErrors == 3);
}

// A frame of the cover trackpad's multitouch route as CoverMt hands it to sendMt: two fingers touching (a scroll), the button's bit.
// by: how far both have gone up.
static pianokeyboard::CoverMtFrame twoFingers(int32_t by = 0)
{
  pianokeyboard::CoverMtFrame frame = {};
  for (unsigned i = 0; i < 2; ++i) {
    frame.f[i].id = uint8_t(i + 1);
    frame.f[i].x = i ? pianotouch::kMtMaxX : pianotouch::kMtMinX;
    frame.f[i].y = (i ? 0 : pianotouch::kMtMinY) + by;
    frame.f[i].type = uint8_t(pianotouch::kMtTypeIndex + i);
    frame.f[i].state = pianotouch::kMtStateTouching;
  }
  frame.n = 2;
  frame.button = 1;
  return frame;
}

// The cover trackpad's multitouch route (the default piano-keyboard-mt=1): a touch of two or more counted fingers leaves by sendMt,
// by the multitouch device, not by the pointer device's reports, so it has to count by itself (Wn8030Piano.h: the claim silences
// the plain pointer).
static void coverTrackpadMultitouch()
{
  using pianokeyboard::Kind;
  reset();
  gNowMs = 5000;
  PianoKeyboard driver;
  // a scroll: every frame is further up, by enough to count (kMtActivityMoveY) from one frame to the next
  int32_t by = 0;
  pianokeyboard::CoverMtFrame frame = twoFingers();
  const auto scroll = [&] {
    by = by ? 0 : pianokeyboard::kMtActivityMoveY;
    frame = twoFingers(by);
  };
  const uint8_t pointer[7] = {};
  // no multitouch device (piano-keyboard-mt=0, or it failed to publish): nothing delivered, nothing tickled
  driver.sendMt(frame, gNowMs);
  CHECK(gTickles == 0 && driver.fMtSent == 0);
  PianoKeyboardHID keys, pad;
  PianoKeyboardMT mt;
  driver.fHid[0] = &keys;
  driver.fHid[1] = &pad;
  driver.fMtHid = &mt;
  driver.fMtEpochMs = 1000;
  // a two-finger frame macOS took: once, the multitouch device as the sender, NX_NULLEVENT as the type; the frame is the kexts' own
  // builder's (MtHid.h: a 12-byte header and 9 bytes a finger); by this device only, the counters as before
  driver.sendMt(frame, gNowMs);
  CHECK(gTickles == 1 && gLastSender == &mt && gLastType == 0 && mt.reports == 1 && gReportLength == 12 + 9 * 2);
  CHECK(driver.fMtSent == 1 && driver.fMtErrors == 0 && keys.reports == 0 && pad.reports == 0);
  // a two-finger scroll at the pad's rate (a frame every 8 ms): the frames at 8 ms ... 96 ms do not tickle again
  for (unsigned i = 0; i < 12; ++i) {
    advanceMs(8);
    scroll();
    driver.sendMt(frame, gNowMs);
  }
  CHECK(mt.reports == 13 && driver.fMtSent == 13 && gTickles == 1);
  // the frame at 104 ms does
  advanceMs(8);
  scroll();
  driver.sendMt(frame, gNowMs);
  CHECK(gTickles == 2 && gLastSender == &mt && mt.reports == 14);
  // macOS has the device offline: taken as refused, counted as an error, never a tickle, however long since the last
  mt.answer = kIOReturnOffline;
  advanceMs(1000);
  scroll();
  driver.sendMt(frame, gNowMs);
  CHECK(gTickles == 2 && mt.reports == 15 && driver.fMtSent == 15 && driver.fMtErrors == 1);
  // another refusal
  mt.answer = kIOReturnNotReady;
  driver.sendMt(frame, gNowMs);
  CHECK(gTickles == 2 && mt.reports == 16 && driver.fMtSent == 16 && driver.fMtErrors == 2);
  // the report could not be built: handleReport is never reached
  mt.answer = kIOReturnSuccess;
  gNoMemory = true;
  driver.sendMt(frame, gNowMs);
  CHECK(gTickles == 2 && mt.reports == 16 && driver.fMtSent == 17 && driver.fMtErrors == 3);
  gNoMemory = false;
  // taken again: the gap is long over, so at once
  driver.sendMt(frame, gNowMs);
  CHECK(gTickles == 3 && gLastSender == &mt && mt.reports == 17);
  // the end sequence's empty frame (no fingers, 20 ms after the lift) is a report too: inside the gap, taken, no tickle
  pianokeyboard::CoverMtFrame empty = {};
  empty.dtMs = 20;
  advanceMs(8);
  driver.sendMt(empty, gNowMs);
  CHECK(gTickles == 3 && mt.reports == 18 && driver.fMtSent == 19 && gReportLength == 12);
  // The pointer device has a limiter of its own (the multitouch device is a second device: one cover trackpad, two HID devices):
  // its report 8 ms after that frame tickles too, on its own gap.
  advanceMs(8);
  driver.send(Kind::touchpad, pointer, sizeof pointer);
  CHECK(gTickles == 4 && gLastSender == &pad && pad.reports == 1 && keys.reports == 0);
  // at 1128 ms neither gap is over: the multitouch device's runs from 1104 ms, the pointer device's from 1120 ms
  advanceMs(8);
  scroll();
  driver.sendMt(frame, gNowMs);
  driver.send(Kind::touchpad, pointer, sizeof pointer);
  CHECK(gTickles == 4 && mt.reports == 19 && pad.reports == 2);
  // at 1220 ms both gaps are over (1204 and 1220): each device tickles
  advanceMs(92);
  scroll();
  driver.sendMt(frame, gNowMs);
  CHECK(gTickles == 5 && gLastSender == &mt);
  driver.send(Kind::touchpad, pointer, sizeof pointer);
  CHECK(gTickles == 6 && gLastSender == &pad && mt.reports == 20 && pad.reports == 3);
  // W-186, the touch screen's rule: two fingers resting on the pad are a frame each 8 ms and count no more (a wobble under the
  // threshold included); moved past it: once; lifted: once, and the gone and empty frames after the lift are nobody's.
  const uint32_t rest = gTickles;
  for (unsigned i = 0; i < 1000; ++i) {
    advanceMs(8);
    driver.sendMt(twoFingers(by + (i % 2 ? pianokeyboard::kMtActivityMoveY - 1 : 0)), gNowMs);
  }
  CHECK(gTickles == rest && mt.reports == 1020);
  advanceMs(8);
  driver.sendMt(twoFingers(by + pianokeyboard::kMtActivityMoveY), gNowMs);
  CHECK(gTickles == rest + 1);
  advanceMs(1000);
  pianokeyboard::CoverMtFrame end = twoFingers(by);
  for (auto &f : end.f) f.state = pianotouch::kMtStateLift;
  driver.sendMt(end, gNowMs);
  CHECK(gTickles == rest + 2);
  advanceMs(1000);
  for (auto &f : end.f) f.state = pianotouch::kMtStateGone;
  driver.sendMt(end, gNowMs);
  driver.sendMt(empty, gNowMs);
  CHECK(gTickles == rest + 2);
}

// Reports macOS did not take leave no contact behind: the next hold, with the same identifiers at the same place, is a landing.
static void coverTrackpadRefused()
{
  using Origin = pianokeyboard::Origin;
  const auto frame = [](uint8_t state) {
    pianokeyboard::CoverMtFrame f = twoFingers();
    for (auto &finger : f.f) finger.state = state;
    return f;
  };
  const pianokeyboard::CoverMtFrame start = frame(pianotouch::kMtStateStart), touching = frame(pianotouch::kMtStateTouching),
                                    lift = frame(pianotouch::kMtStateLift), gone = frame(pianotouch::kMtStateGone), empty = {};
  // what the two fingers of the second hold send first, and what macOS missed of the first hold's end
  enum class Second { start, lostStart };
  enum class End { refused, refusedDriver, never };
  for (const End end : {End::refused, End::refusedDriver, End::never})
    for (const Second second : {Second::start, Second::lostStart}) {
      if (end == End::never && second == Second::lostStart) continue;   // nothing tells it from the first hold
      reset();
      gNowMs = 1000;
      PianoKeyboard driver;
      PianoKeyboardMT mt;
      driver.fMtHid = &mt;
      driver.sendMt(start, gNowMs);
      advanceMs(1000);
      driver.sendMt(touching, gNowMs);
      CHECK(gTickles == 1);
      advanceMs(1000);
      mt.answer = kIOReturnOffline;
      if (end != End::never)
        for (const auto *f : {&lift, &gone, &empty}) driver.sendMt(*f, gNowMs, end == End::refusedDriver ? Origin::driver : Origin::cover);
      advanceMs(1000);
      if (second == Second::lostStart) driver.sendMt(start, gNowMs);
      CHECK(gTickles == 1);
      mt.answer = kIOReturnSuccess;
      driver.sendMt(second == Second::start ? start : touching, gNowMs);
      CHECK(gTickles == 2 && gLastSender == &mt);
      // and it rests like any other, a frame macOS did not take in between included
      for (unsigned i = 0; i < 100; ++i) {
        advanceMs(8);
        mt.answer = i == 50 ? kIOReturnNotReady : kIOReturnSuccess;
        driver.sendMt(touching, gNowMs);
      }
      CHECK(gTickles == 2);
    }
}

// ------------------------------------------------------------------------------------------------------------------- the power changes
// A touchpad report as the cover's touch frames carry it (tests/keyboard_host.cpp's touchpad): the buttons and up to three
// {flags, id, x, y}. kTouch: touching, in range, valid.
struct Finger { uint8_t flags, id; uint16_t x, y; };
static constexpr uint8_t kTouch = 1 | 2 | 4;
static void touchpad(uint8_t out[kTouchpadBytes], uint8_t buttons, std::initializer_list<Finger> fingers)
{
  std::memset(out, 0, kTouchpadBytes);
  out[0] = kIdTouchpad;
  out[1] = buttons;
  unsigned i = 0;
  for (const Finger &f : fingers) {
    uint8_t *p = out + 2 + 8 * i++;
    p[0] = f.flags;
    p[1] = f.id;
    putLe16(p + 4, f.x);
    putLe16(p + 6, f.y);
  }
  out[26] = uint8_t(i);
}

// PianoKeyboard at a power change: the kext's own applyCover and releaseAll over its own CoverPower, Pointer, Keys and KeyWatch.
// Live on pad2 (installed step 3.1, no cover, 2026-12-10 05:28:27 and :58; host-checks/20261210-display-blip/LIVE-pad2-blip-0526.txt):
// at each display off the kernel printed `PMRD: requestUserActive from PianoKeyboardHID (0x100000294)` and `... (0x100000297)` `for
// kIOHIDSystemActivityTickle nxEvent: 0x5230000` 66 and 93 ms after powerd's off, and powerd turned the display on at once ("Display
// is asleep on activity tickle. Lets turn it on"). 0x5230000 is IOHIDSystem's own print of NX_NULLEVENT, the type the tickle passes
// (27.3 IOHIDFamily 0xab86040: 0x5230000 | type << 2): the keyboard device's first release report and the touchpad device's, both
// from releaseAll. The releases must keep reaching macOS (a key held at the off is not left down there, the pointer and the filters
// start clean); nobody pressed them, so they must not tickle. Every gap is let past before each change: a release that tickled would
// show.
static void coverPowerChanges()
{
  using pianokeyboard::Kind;
  using Step = CoverPower::Step;
  reset();
  gNowMs = 5000;
  PianoKeyboard d;
  PianoKeyboardHID keys, pad;
  PianoKeyboardMT mt;
  d.fHid[0] = &keys;
  d.fHid[1] = &pad;
  d.fMtHid = &mt;
  d.fMtEpochMs = 1000;
  // readDisplay's, sleepPark's and the loop's step, as the serving thread applies each
  const auto display = [&](int state, const char *why) {
    const Step s = d.fCover.display(state, gNowMs);
    d.applyCover(s, why);
    return s;
  };
  const auto systemSleep = [&](bool asleep, const char *why) {
    const Step s = d.fCover.sleep(asleep, gNowMs);
    d.applyCover(s, why);
    return s;
  };
  const auto earlyWakeEnded = [&](const char *why) {
    const Step s = d.fCover.tick(gNowMs);
    d.applyCover(s, why);
    return s;
  };
  const auto counts = [&] {   // the reports the three devices had
    struct { unsigned keys, pad, mt; } c = {keys.reports, pad.reports, mt.reports};
    return c;
  };

  // (a) No cover, nothing held, piano-keyboard-blank=1: the display goes off. The keyboard device has the key release and the
  // consumer release, the touchpad device the pointer release; the MCU is blanked; IOHIDSystem is told nothing.
  d.fCover.configure(true);
  const auto a0 = counts();
  CHECK(display(1, "display on") == Step::none && counts().keys == a0.keys);
  CHECK(display(0, "display off") == Step::blank && d.blanks == 1 && !d.fCover.running());
  CHECK(counts().keys == a0.keys + 2 && counts().pad == a0.pad + 1 && counts().mt == a0.mt);
  CHECK(gTickles == 0 && gLastSender == nullptr);
  // on again: nothing is posted (the cover's own reports are the cover's); off once more, a second later: still nothing told
  advanceMs(1000);
  CHECK(display(1, "display on") == Step::unblank && d.unblanks == 1);
  CHECK(counts().keys == a0.keys + 2 && counts().pad == a0.pad + 1 && gTickles == 0);
  advanceMs(1000);
  CHECK(display(0, "display off") == Step::blank && d.blanks == 2);
  CHECK(counts().keys == a0.keys + 4 && counts().pad == a0.pad + 2 && gTickles == 0);
  // a system sleep with the display on (pmset sleepnow): the release, then the blank with it; the wake unblanks
  advanceMs(1000);
  CHECK(display(1, "display on") == Step::unblank);
  advanceMs(1000);
  CHECK(systemSleep(true, "system sleep") == Step::blank && d.blanks == 3 && d.fCover.asleep());
  CHECK(counts().keys == a0.keys + 6 && counts().pad == a0.pad + 3 && gTickles == 0);
  CHECK(systemSleep(false, "system wake") == Step::unblank && gTickles == 0);
  // the display off first, as a sleep takes it (IOMFB's system power state), then the sleep: nothing new, nothing told
  advanceMs(1000);
  CHECK(display(0, "display off") == Step::blank && counts().keys == a0.keys + 8 && counts().pad == a0.pad + 4 && gTickles == 0);
  advanceMs(1000);
  CHECK(systemSleep(true, "system sleep") == Step::none && counts().keys == a0.keys + 8 && gTickles == 0);
  CHECK(systemSleep(false, "system wake") == Step::none && gTickles == 0);   // a resume without a display-on sends nothing
  advanceMs(1000);
  CHECK(display(1, "display on") == Step::unblank && gTickles == 0);
  // piano-keyboard-blank=0: a display off is no step at all; a system sleep releases and leaves the MCU running
  d.fCover.configure(false);
  advanceMs(1000);
  CHECK(display(0, "display off") == Step::none && counts().keys == a0.keys + 8 && d.fCover.running() && gTickles == 0);
  CHECK(systemSleep(true, "system sleep") == Step::release);
  CHECK(counts().keys == a0.keys + 10 && counts().pad == a0.pad + 5 && d.fCover.running() && gTickles == 0);
  CHECK(systemSleep(false, "system wake") == Step::none && gTickles == 0);
  d.fCover.configure(true);

  // (b) The cover attached (link ok) and idle: the same off, the same three releases, no tickle.
  d.fCover.observeAttach(0x31);   // the connected bit and the 0x30 verdict bits: link ok
  advanceMs(1000);
  CHECK(display(1, "display on") == Step::none && d.fCover.link() == KeyboardLink::ok);
  const auto b0 = counts();
  advanceMs(1000);
  CHECK(display(0, "display off") == Step::blank);
  CHECK(counts().keys == b0.keys + 2 && counts().pad == b0.pad + 1 && counts().mt == b0.mt && gTickles == 0);
  // With a key, the left button and two fingers down at the off (two fingers: the multitouch route, piano-keyboard-mt=1). The
  // reports that put them down are the cover's: they tickle. The off releases all of them, on all three devices, and tells
  // IOHIDSystem nothing.
  advanceMs(1000);
  CHECK(display(1, "display on") == Step::unblank);
  const uint8_t a[9] = {kIdKeyboard, 0, 0, 0x04, 0, 0, 0, 0, 0};   // 'a' as the cover sends it
  uint8_t keyReport[kKeyboardBytes], tp[kTouchpadBytes], pointer[2][kPointerBytes];
  CoverMtOut mo;
  const uint32_t h0 = gTickles;
  CHECK(!d.fKeyFilter.filter(a, keyReport) && d.send(Kind::keyboard, keyReport, kKeyboardBytes) == kIOReturnSuccess);
  std::memcpy(d.fLastKeys, a, kKeyboardBytes);
  touchpad(tp, 1, {{kTouch, 1, 800, 800}, {kTouch, 2, 1600, 1200}});
  const unsigned n = d.fPointer.touch(tp, gNowMs, pointer, &mo);
  for (unsigned i = 0; i < n; ++i) d.send(Kind::touchpad, pointer[i], kPointerBytes);
  for (unsigned i = 0; i < mo.frameCount; ++i) d.sendMt(mo.frames[i], gNowMs);
  // The press is the plain pointer's even while claimed (W-176: the frame header's button reaches nothing under TopCase's
  // trackpad class): two fingers together pressing are its right button, buttons only.
  CHECK(mo.claimed && mo.frameCount == 1 && n == 1 && pointer[0][0] == 2);
  CHECK(gTickles == h0 + 3 && gLastSender == &mt);   // the key, the press by the pointer device, the fingers' frame by the MT device
  const uint32_t held = gTickles;
  const auto b1 = counts();
  advanceMs(1000);
  CHECK(display(0, "display off") == Step::blank);
  // keyboard: the key release and the consumer release; touchpad: the pointer release; multitouch: lift, gone, empty
  CHECK(counts().keys == b1.keys + 2 && counts().pad == b1.pad + 1 && counts().mt == b1.mt + 3);
  CHECK(gTickles == held);
  // and nothing stays down or tracked: the pointer's tracker and the filters are as after a release
  CoverMtOut again;
  d.fPointer.mtRelease(&again);
  CHECK(again.frameCount == 0 && d.fKeyFilter.sent()[0] == 0 && d.fLastKeys[3] == 0);

  // (c) A real key while the display is off: gpio95 rose, the MCU woke (the early wake) and its drained frame is a key. That is the
  // user, and it tickles as it always did, by the keyboard device. (Each count is taken from the moment before, so this says the
  // same whether or not a release tickled.)
  gDrained = [](PianoKeyboard &k) {
    const uint8_t key[kKeyboardBytes] = {kIdKeyboard, 0, 0, 0x05, 0, 0, 0, 0, 0};   // 'b'
    k.send(Kind::keyboard, key, kKeyboardBytes);
  };
  advanceMs(1000);
  const uint32_t c1 = gTickles;
  CHECK(d.fCover.display() == 0 && !d.fCover.running());
  CHECK(d.fCover.wakeRequest(true, gNowMs) == Step::unblank && d.fCover.display() == 0);
  d.applyCover(Step::unblank, "gpio95 rising, the display may wake");
  CHECK(d.fCover.running() && d.fCover.display() == 0 && counts().keys == b1.keys + 3);
  CHECK(gTickles == c1 + 1 && gLastSender == &keys);
  gDrained = nullptr;
  // a trackpad report of the cover's while the display is still off (the MCU is up for its 10 s): the user again, by the touchpad device
  const uint8_t move[kPointerBytes] = {0, 3, 0, 0, 0, 0, 0};
  advanceMs(100);
  CHECK(d.send(Kind::touchpad, move, kPointerBytes) == kIOReturnSuccess && gTickles == c1 + 2 && gLastSender == &pad);
  // (d) The cover's consumer keys (report 6: a power, sleep or brightness key rides it): the route is as it was, and it tickles.
  const uint8_t consumer[kConsumerBytes] = {kIdConsumer, 0x30, 0};   // Consumer Control: Power
  advanceMs(100);
  CHECK(d.send(Kind::keyboard, consumer, kConsumerBytes) == kIOReturnSuccess);
  CHECK(gTickles == c1 + 3 && gLastSender == &keys);
  // the early wake's 10 s end with the display still off: blanked again, the release posted, nothing told
  const auto c0 = counts();
  advanceMs(CoverPower::kEarlyWakeMs);
  CHECK(earlyWakeEnded("the display stayed off after the early wake") == Step::blank && !d.fCover.running());
  CHECK(counts().keys == c0.keys + 2 && counts().pad == c0.pad + 1 && gTickles == c1 + 3 && d.fCover.earlyTimeouts() == 1);
  // the release itself (a detach with the display on, a closing cover under piano-keyboard-lid-drop=1): never a tickle either
  advanceMs(1000);
  d.releaseAll();
  CHECK(counts().keys == c0.keys + 4 && counts().pad == c0.pad + 2 && gTickles == c1 + 3);
}

// PR #964's input path, compiled from each production delivery function: touch, a key and a cover multitouch frame all notify
// PianoDpu. full_still_1227.h's input case proves the other side: that notification re-arms vsync and resets the quiet countdown.
static void displayInputDelivery()
{
  using namespace pianotouch;
  using namespace pianokeyboard;
  reset();
  FakeHid screen, keys, mt;
  touch::PianoTouch touch;
  touch.fScreen = &screen;
  uint8_t report[kScreenReportBytes] = {};
  CHECK(touch.sendNative(report, NativeSource{NativeOrigin::finger, 0, 0}) && gDisplayInputs == 1);
  PianoKeyboard keyboard;
  keyboard.fHid[0] = &keys;
  const uint8_t key[kKeyboardBytes] = {};
  CHECK(keyboard.send(Kind::keyboard, key, sizeof key) == kIOReturnSuccess && gDisplayInputs == 2);
  keyboard.fMtHid = &mt;
  keyboard.sendMt(twoFingers(), gNowMs);
  CHECK(gDisplayInputs == 3);
}

static void usbPointer()
{
  reset();
  const uint8_t report[7] = {};
  // no pointer device: nothing delivered, nothing tickled
  CHECK(hidSend(1, report, sizeof report) == false && gTickles == 0);
  PianoUsbHID keys, pointer;
  gHidDevice[0] = &keys;
  gHidDevice[1] = &pointer;
  // the pointer's move macOS took: once, the pointer device as the sender
  CHECK(hidSend(1, report, sizeof report) == true);
  CHECK(gTickles == 1 && gLastSender == &pointer && gLastType == 0 && pointer.reports == 1);
  // a move stream at 200 Hz: 95 ms of it does not tickle again
  for (unsigned i = 0; i < 19; ++i) {
    advance(5);
    CHECK(hidSend(1, report, sizeof report) == true);
  }
  CHECK(pointer.reports == 20 && gTickles == 1);
  advance(5);
  CHECK(hidSend(1, report, sizeof report) == true && gTickles == 2);
  // macOS refused it: never a tickle
  pointer.answer = kIOReturnNotReady;
  advance(1000);
  CHECK(hidSend(1, report, sizeof report) == false && gTickles == 2 && gHid.sendErrors == 1);
  // the report could not be built: handleReport is never reached
  pointer.answer = kIOReturnSuccess;
  gNoMemory = true;
  CHECK(hidSend(1, report, sizeof report) == false && gTickles == 2 && pointer.reports == 22);
  gNoMemory = false;
  CHECK(hidSend(1, report, sizeof report) == true && gTickles == 3 && pointer.reports == 23);
  // hidReleaseAll's release (a report of zeros) is a report too: taken, and it tickles as any taken report does
  advance(100);
  const uint8_t release[7] = {};
  CHECK(hidSend(1, release, sizeof release) == true && gTickles == 4);
}

int main()
{
  touchScreen();
  touchScreenActivity();
  coverKeyboard();
  coverTrackpadMultitouch();
  coverTrackpadRefused();
  coverPowerChanges();
  displayInputDelivery();
  usbPointer();
  if (failures) {
    fprintf(stderr, "hid_delivery_host: %d failure(s)\n", failures);
    return 1;
  }
  puts("hid_delivery_host: ok");
  return 0;
}
