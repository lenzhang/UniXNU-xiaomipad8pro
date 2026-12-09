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
//   a report macOS refused, a missing device or a report that could not be built never tickles;
//   a second report inside 100 ms does not tickle, one after it does; another device's report follows its own gap;
//   the cover trackpad's multitouch frames count through the multitouch device, whose limiter is its own beside the pointer's.
// Built by run-hid-activity-host.sh with the four PIANO_HID_DELIVERY_* paths; not standalone (scripts/ci/self-tests.skip).
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include "PianoHidActivity.h"
#include "HidDescriptors.h"
#include "Wn8030Piano.h"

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

static bool gNoMemory;                       // withBytes answers null: the report is not built
static unsigned gReportLength;               // the bytes of the report last built
struct IOBufferMemoryDescriptor {
  unsigned length;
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
  IOReturn answer = kIOReturnSuccess;        // what handleReport returns
  unsigned reports = 0;                      // how many reports it had
  IOReturn handleReport(IOBufferMemoryDescriptor *) { ++reports; return answer; }
};

// What else the three functions call: the input boost's event, the GPU boost's, the notes (not looked at here).
namespace pianoperf { enum Source : uint32_t { kTouch = 1, kKeyboard = 2, kPointer = 3, kButtons = 4 }; }
static struct { unsigned calls; void notify(uint32_t) { ++calls; } } gPerfInput;
static struct { unsigned calls; void note() { ++calls; } } gGpuBoost;
template <class... A> static void note(const char *, A...) {}

// ----------------------------------------------------------------------------------------------------------------- PianoTouch.cpp
constexpr unsigned kScreenReportBytes = 61;   // TouchScreenHid.h: report ID 1 and ten finger slots
using PianoTouchScreen = FakeHid;
struct PianoTouch {
  PianoTouchScreen *fScreen = nullptr;
  uint32_t fNativeDropped = 0, fNativeSent = 0, fNativeErrors = 0;
  bool sendNative(const uint8_t *bytes);
};
#include PIANO_HID_DELIVERY_TOUCH

// ------------------------------------------------------------------------------------------------------------- PianoKeyboard.cpp
using namespace pianokeyboard;   // as the kext's source has it: send's parameter is Kind, unqualified
using PianoKeyboardHID = FakeHid;
using PianoKeyboardMT = FakeHid;   // the cover trackpad's multitouch device (piano-keyboard-mt=1): a second device beside the pointer's
struct PianoKeyboard {
  PianoKeyboardHID *fHid[2] = {nullptr, nullptr};
  PianoKeyboardMT *fMtHid = nullptr;
  uint64_t fMtEpochMs = 0, fMtLastMs = 0;
  uint32_t fSent = 0, fSendErrors = 0, fMtSent = 0, fMtErrors = 0;
  IOReturn send(pianokeyboard::Kind kind, const uint8_t *bytes, unsigned length);
  void sendMt(const pianokeyboard::CoverMtFrame &frame, uint64_t now);
};
#include PIANO_HID_DELIVERY_KEYBOARD
#include PIANO_HID_DELIVERY_KEYBOARD_MT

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
  gLastSender = nullptr;
  gLastType = -1;
}

static void touchScreen()
{
  reset();
  PianoTouch driver;
  uint8_t report[kScreenReportBytes] = {};
  // no screen published: nothing delivered, nothing tickled
  CHECK(driver.sendNative(report) == false && gTickles == 0 && driver.fNativeSent == 0);
  PianoTouchScreen screen;
  driver.fScreen = &screen;
  // macOS took it: once, the screen as the sender, NX_NULLEVENT as the type; the counters as before
  CHECK(driver.sendNative(report) == true);
  CHECK(gTickles == 1 && gLastSender == &screen && gLastType == 0);
  CHECK(screen.reports == 1 && driver.fNativeSent == 1 && driver.fNativeDropped == 0 && driver.fNativeErrors == 0);
  // a stream at 250 Hz: the frames at 4 ms ... 96 ms do not tickle again
  for (unsigned i = 1; i < 25; ++i) {
    advance(4);
    CHECK(driver.sendNative(report) == true);
  }
  CHECK(screen.reports == 25 && gTickles == 1);
  // the frame at 100 ms does
  advance(4);
  CHECK(driver.sendNative(report) == true && gTickles == 2);
  // macOS has the screen offline: dropped and counted as an error, never a tickle, however long since the last
  screen.answer = kIOReturnOffline;
  advance(1000);
  CHECK(driver.sendNative(report) == false);
  CHECK(gTickles == 2 && driver.fNativeDropped == 1 && driver.fNativeErrors == 1);
  // another refusal
  screen.answer = kIOReturnNotReady;
  CHECK(driver.sendNative(report) == false && gTickles == 2 && driver.fNativeDropped == 1 && driver.fNativeErrors == 2);
  // the report could not be built: handleReport is never reached
  screen.answer = kIOReturnSuccess;
  gNoMemory = true;
  CHECK(driver.sendNative(report) == false && gTickles == 2 && screen.reports == 28 && driver.fNativeErrors == 3);
  gNoMemory = false;
  // taken again: the gap is long over, so at once
  CHECK(driver.sendNative(report) == true && gTickles == 3 && gLastSender == &screen);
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
static pianokeyboard::CoverMtFrame twoFingers()
{
  pianokeyboard::CoverMtFrame frame = {};
  for (unsigned i = 0; i < 2; ++i) {
    frame.f[i].id = uint8_t(i + 1);
    frame.f[i].x = i ? pianotouch::kMtMaxX : pianotouch::kMtMinX;
    frame.f[i].y = i ? pianotouch::kMtMaxY : pianotouch::kMtMinY;
    frame.f[i].type = uint8_t(pianotouch::kMtTypeIndex + i);
    frame.f[i].state = pianotouch::kMtStateTouching;
  }
  frame.n = 2;
  frame.button = 1;
  return frame;
}

static uint64_t gNowMs = 5000;   // the kexts' own millisecond clock (nowMs), which stamps a frame; it moves with the nanosecond one
static void advanceMs(unsigned ms)
{
  advance(ms);
  gNowMs += ms;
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
  const pianokeyboard::CoverMtFrame frame = twoFingers();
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
    driver.sendMt(frame, gNowMs);
  }
  CHECK(mt.reports == 13 && driver.fMtSent == 13 && gTickles == 1);
  // the frame at 104 ms does
  advanceMs(8);
  driver.sendMt(frame, gNowMs);
  CHECK(gTickles == 2 && gLastSender == &mt && mt.reports == 14);
  // macOS has the device offline: taken as refused, counted as an error, never a tickle, however long since the last
  mt.answer = kIOReturnOffline;
  advanceMs(1000);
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
  driver.sendMt(frame, gNowMs);
  driver.send(Kind::touchpad, pointer, sizeof pointer);
  CHECK(gTickles == 4 && mt.reports == 19 && pad.reports == 2);
  // at 1220 ms both gaps are over (1204 and 1220): each device tickles
  advanceMs(92);
  driver.sendMt(frame, gNowMs);
  CHECK(gTickles == 5 && gLastSender == &mt);
  driver.send(Kind::touchpad, pointer, sizeof pointer);
  CHECK(gTickles == 6 && gLastSender == &pad && mt.reports == 20 && pad.reports == 3);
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
  coverKeyboard();
  coverTrackpadMultitouch();
  usbPointer();
  if (failures) {
    fprintf(stderr, "hid_delivery_host: %d failure(s)\n", failures);
    return 1;
  }
  puts("hid_delivery_host: ok");
  return 0;
}
