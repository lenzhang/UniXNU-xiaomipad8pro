// SPDX-License-Identifier: GPL-2.0-only
// Host adaptation of tests/cover-state.cpp, key-layout.cpp, native-trackpad.cpp,
// gestures.cpp and touchpad-wire.cpp from the Erhai keyboard. See UPSTREAM.
#include "CoverFixture.h"
#include "BitI2c.h"
#include "PianoDevauth.h"
#if __has_include("CoverAttach.h")
#include "CoverAttach.h"
#include "TrackpadDelivery.h"
#include "CoverHid.h"
#endif
#include <cstring>
#include <deque>

using IOReturn = int;
using UInt32 = unsigned;
using vm_size_t = size_t;
using wait_result_t = int;
struct IONotifier {};
struct IOLock {};
struct OSDictionary { void release() {} };
constexpr int kIOReturnSuccess = 0, kIOReturnNotReady = 1, kIOReturnNoMemory = 2;
constexpr int kIODirectionNone = 0, gIOFirstPublishNotification = 0;
constexpr auto kIOHIDBuiltInKey = "Built-In";
static int piano_keyboard_stage;
static void stage(int n, const char *) { piano_keyboard_stage = n; }
static uint64_t now;
static uint64_t nowMs() { return now; }
static void note(const char *, ...) {}
static const char *hex(const void *, size_t, char *, size_t) { return ""; }
static uint32_t bootArg(const char *, uint32_t v) { return v; }
static uint32_t clampArg(uint32_t v, uint32_t a, uint32_t b) { return std::clamp(v,a,b); }
static uint32_t coverAuth;   // piano-keyboard-auth
static uint32_t coverAuthFromDeviceTree() { return coverAuth; }
// The token service, played by the test: its state, the requests it got, the answer it has.
namespace pianodevauth {
static struct Peer {
  AuthService service = AuthService::off;
  unsigned starts = 0, submits = 0;
  uint32_t round = 0;
  uint8_t uid[16] = {}, challenge[16] = {};
  bool answered = false, ok = false;
} peer;
bool start(void (*)(void *), void *) { ++peer.starts; peer.service = AuthService::starting; return true; }
AuthService state() { return peer.service; }
bool submit(uint32_t round, const uint8_t uid[16], const uint8_t challenge[16]) {
  ++peer.submits;
  peer.round = round;
  memcpy(peer.uid,uid,16);
  memcpy(peer.challenge,challenge,16);
  return peer.service == AuthService::ready;
}
bool take(uint32_t *round, bool *ok, uint8_t token[16]) {
  if (!std::exchange(peer.answered,false)) return false;
  *round = peer.round;
  *ok = peer.ok;
  for (unsigned i = 0; i < 16; ++i) token[i] = uint8_t(peer.uid[i] ^ peer.challenge[i]);
  return true;
}
}
static bool screenVeto(void *, uint32_t) { return false; }
static unsigned starts, failuresLeft, samples, serving, resets;
static uint8_t piano_keyboard_firmware[kImageCode + 4];
static constexpr uint64_t piano_keyboard_firmware_size = sizeof piano_keyboard_firmware;
static void lineScl(void *, bool) {}
static void lineSda(void *, bool) {}
enum { kSleep, kReset, kIrq, kSda, kScl, kStatus };
static void drive(int pin, bool high) { if (pin == kReset && !high) ++resets; }
static bool level(int) { return true; }
static void IOSleep(unsigned ms) { now += ms; }
namespace pianoboot { constexpr unsigned kDefaultKeyboardLevel = 2; }
namespace pianodisplay { int readState(void *) { return 1; } }
namespace pianobacklight {
bool keysEnabled() { return true; }
void step(int, const char *) {}
}
namespace pianopower { struct DarkPoller {}; }
namespace pianoirq {
struct MissGuard {};
MissGuard missGuard(int) { return {}; }
struct Waiter {
  volatile uint64_t gen = 0;
  unsigned now() { return 0; }
  void kick() {}
  void wait(unsigned, unsigned, bool) {}
};
template<class... A> void waitFor(A...) {}
namespace tlmm {
enum class Trigger {};
constexpr unsigned kSlots = 1;
struct Shared { volatile uint64_t gen[kSlots]; };
struct Pin {
  Shared *s = nullptr;
  unsigned slot = 0, wakeSlot = 0;
  bool open(const char *, unsigned, uintptr_t, Trigger, char *, size_t, bool, unsigned) { return false; }
  bool live() { return false; }
  unsigned gen() { return 0; }
  bool latched() { return false; }
  void arm() {}
  void mask() {}
  void wakeWaiter() {}
};
}
}
namespace pianoperf { enum { kKeyboard, kPointer }; }
static struct { void notify(int) {} } gPerfInput;
static struct { void note() {} } gGpuBoost;
static unsigned contactBoosts;
extern "C" void piano_gpu_contact_begin(void) { ++contactBoosts; }
extern "C" void piano_dpu_display_input(void) {}
TouchpadDescriptor gTouchpad = kTouchpadDefault;

using Data = std::vector<uint8_t>;
struct IOMemoryDescriptor {
  Data bytes;
  static IOMemoryDescriptor *withBytes(const uint8_t *p, size_t n, int) {
    return new IOMemoryDescriptor{{p,p+n}};
  }
};
using IOBufferMemoryDescriptor = IOMemoryDescriptor;
#define OSSafeReleaseNULL(p) do { delete (p); (p) = nullptr; } while (0)
#define OSTypeAlloc(T) new T
struct IOService {
  static OSDictionary *serviceMatching(const char *) { return nullptr; }
  template<class... A> static IONotifier *addMatchingNotification(A...) { return nullptr; }
  int attached = -1;
  unsigned verdicts = 0;
  uint64_t pauses = 0, pausesBusy = 0;
  void setProperty(const char *key, uint64_t value, int) {
    if (std::string_view(key) == "piano-keyboard-attached") { attached = int(value); ++verdicts; }
    else if (std::string_view(key) == "TouchpadPauses") pauses = value;
    else if (std::string_view(key) == "TouchpadPausesWorkerBusy") pausesBusy = value;
  }
  template<class... A> void setProperty(A...) {}
};
static int failChild;
struct PianoKeyboardHID {
  Kind fKind = Kind::keyboard;
  void (*fLeds)(void *, uint8_t) = nullptr;
  void *fLedsContext = nullptr;
  bool vendor = false, refuse = false;
  std::vector<Data> reports;
  unsigned tickles = 0;
  struct { bool tickle(PianoKeyboardHID *h) { ++h->tickles; return true; } } fActivity;
  IOReturn newReportDescriptor(IOMemoryDescriptor **) const;
  bool init(void *) { return true; }
  bool attach(void *) { return true; }
  void detach(void *) {}
  bool start(void *) {
    if (failChild == int(fKind)) { failChild = -1; return false; }
    return true;
  }
  void setProperty(std::string_view name, bool v) { if (name == "AppleVendorSupported") vendor = v; }
  unsigned getRegistryEntryID() { return 1; }
  int handleReport(IOMemoryDescriptor *r) {
    if (std::exchange(refuse, false)) return kIOReturnNoMemory;
    reports.push_back(r->bytes);
    return 0;
  }
};
struct PianoKeyboardMT : PianoKeyboardHID {
  struct { int width, height; } fSurface;
  struct {
    template<class... A> void user(A...) {}
    template<class... A> void refused(A...) {}
    void driver() {}
  } fContacts;
};
struct HostBus {
  std::deque<WireFrame> frames;
  std::vector<std::pair<int,int>> commands;
  std::vector<uint8_t> last;
  bool nack = false;
  bool *sleepAfterHeader = nullptr;
  uint8_t cmd = 0, state = kStateIdle;
  unsigned failedByte = 0, blocks = 0;
  I2c write(uint8_t, const uint8_t *data, unsigned size) {
    if (data[0] == kRegBoot) {
      cmd = data[1];
      if (cmd == kRomHeader) {
        state = kStateHeader;
        if (sleepAfterHeader && starts == 2) *sleepAfterHeader = true;
      }
      if (cmd == kRomVerify) state = kStateVerified;
      if (cmd == kRomData) {
        CHECK(size == kDataWire && state == kStateHeader);
        ++blocks;
        if (failuresLeft) { --failuresLeft; return I2c::nackData; }
      }
      return I2c::ok;
    }
    CHECK(size == kCommandWire);
    commands.emplace_back(data[7], data[9]);
    last.assign(data, data + size);
    return std::exchange(nack,false) ? I2c::nackData : I2c::ok;
  }
  I2c writeRead(uint8_t, const uint8_t *, unsigned, uint8_t *data, unsigned size) {
    if (size == 1) {
      *data = cmd == kRomId ? kBootId : state;
      return I2c::ok;
    }
    CHECK(size == kFrameBytes);
    if (frames.empty()) memset(data,0,size);
    else { memcpy(data,frames.front().data(),size); frames.pop_front(); }
    return I2c::ok;
  }
  bool recover() { return true; }
};
#include "continuity.inc"

struct EndOfInput {};

void PianoKeyboard::survey() { fHall = 1; }
bool PianoKeyboard::setupPins() { ++starts; fBus.state = kStateIdle; return true; }
bool PianoKeyboard::setupRails() { return true; }
void PianoKeyboard::serve() { ++serving; }
void PianoKeyboard::pollHall(uint64_t ms) {
  if (++samples > 6) throw EndOfInput{};
  if (samples % 3 == 2) acceptHall(0, ms, "");
  if (samples % 3 == 0) acceptHall(1, ms, "");
}
void PianoKeyboard::pollHall2(uint64_t) {}
void PianoKeyboard::armHallEdge() {}
void PianoKeyboard::armHallEdge2() {}
void PianoKeyboard::armIrq() {}
bool PianoKeyboard::hallChangedOnArm() { return false; }
void PianoKeyboard::waitForResume() { fSleepWanted = false; ++fSleeps; }
void PianoKeyboard::lidNotify(bool) {}
void PianoKeyboard::authLog() {}
void PianoKeyboard::authWake(void *) {}
void PianoKeyboard::published(const char *) {}
void PianoKeyboard::ledRequest(void *, uint8_t) {}
bool PianoKeyboard::eventServicePublished(void *, void *, IOService *, IONotifier *) { return true; }

static void input(PianoKeyboard &d, std::initializer_list<Bytes> reports) {
  d.fBus.frames.push_back(packet(reports));
  CHECK(d.readFrame());
}
static int count(PianoKeyboard &d, int command, int value) {
  const auto &c = d.fBus.commands;
  return int(std::count(c.begin(),c.end(),std::pair{command,value}));
}
static std::array<uint8_t,16> padState(uint8_t value) {
  std::array<uint8_t,16> r{0x22,0x31,0x38,0x80,kCmdTouchpad,1,value};
  r[7] = sum8(r.data(),7);
  return r;
}
// BSD-2-Clause-Patent, tests/key-layout.cpp. Count input bits after the ID.
static unsigned fieldBit(const Data &d, uint16_t page, uint16_t usage) {
    unsigned size=0, count=0, bit=0; uint32_t currentPage=0, first=0;
    for(unsigned i=0;i<d.size();) {
        const unsigned length=d[i]&3; uint32_t v=0;
        for(unsigned b=0;b<length;++b) v|=uint32_t(d[i+1+b])<<(8*b);
        switch(d[i]&0xfc) {
        case 0x04: currentPage=v; break;
        case 0x08: case 0x18: first=v; break;
        case 0x74: size=v; break;
        case 0x94: count=v; break;
        case 0x80:
            if(size==1 && !(v&1) && currentPage==page && usage>=first && usage<first+count) return bit+usage-first;
            bit+=size*count;
            break;
        }
        i+=1+length;
    }
    return 0;
}
// The cover's three authentication messages (Wn8030Piano.h), as short as they may be.
static std::array<uint8_t,16> authAsk(uint8_t value) {
  std::array<uint8_t,16> r{0x22,0x31,0x38,0x80,0x24,1,value};
  r[7] = sum8(r.data(),7);
  return r;
}
static std::array<uint8_t,32> authUid() {
  std::array<uint8_t,32> r{0x23,0x31,0x38,0x80,0x31,18};
  for (unsigned i = 0; i < 16; ++i) r[8+i] = uint8_t(0x10+i);
  return r;
}
static std::array<uint8_t,63> authChallenge() {   // id 0x24: to the end of the frame
  std::array<uint8_t,63> r{0x24,0x31,0x38,0x80,0x32,32};
  for (unsigned i = 0; i < 16; ++i) r[22+i] = uint8_t(0x90+3*i);
  return r;
}
static unsigned cases, failed;
template<class Test> static void runCase(const char *title, Test test) {
  readArgs();
  failChild = -1;
  pianodevauth::peer = {};
  now = 1000;
  starts = samples = failuresLeft = serving = resets = 0;
  PianoKeyboard d;
  d.configure();
  bool ok = test(d);
  printf("%s %s\n",ok ? "PASS" : "FAIL",title);
  ++cases;
  failed += !ok;
}
static void attach(PianoKeyboard &d) {
  CHECK(d.publish());
  input(d,{coverState(0x23)});
}
static void sleepWake(PianoKeyboard &d) {
  d.applyCover(d.fCover.sleep(true,now++),"sleep");
  d.applyCover(d.fCover.sleep(false,now++),"wake");
}
int main() {
  memcpy(piano_keyboard_firmware + kImageHeader, "NANO IC", 7);
  putLe32(piano_keyboard_firmware + kImageHeader + 48, 4);
  const KeyReport held{5,0x0a,0,4};
  const auto two = contacts(0,2,{{1,500,500},{2,700,500}});
  const auto move = contacts(0,2,{{2,750,500},{1,550,500}});
  const auto drag = contacts(1,2,{{1,500,500},{2,700,500}});
  runCase("failed initialization waits for each new Hall opening", [](auto &d) {
    failuresLeft = 2;
    try { d.run(); } catch (EndOfInput &) {}
    return starts == 3 && samples == 6 && serving == 1 && resets == 2 && d.fBus.blocks == 3;
  });
  runCase("sleep interrupts a recovery transfer before data", [](auto &d) {
    failuresLeft = 1;
    d.fBus.sleepAfterHeader = &d.fSleepWanted;
    try { d.run(); } catch (EndOfInput &) {}
    return starts == 3 && serving == 1 && d.fSleeps == 1 && d.fBus.blocks == 2;
  });
  runCase("failed HID sibling restarts at a2 with one keyboard", [](auto &d) {
    failChild = int(Kind::touchpad);
    try { d.run(); } catch (EndOfInput &) {}
    auto *kbd = d.fHid[0];
    if (serving) input(d,{coverState(0x23)});
    return serving && kbd && kbd == d.fHid[0] && d.fHid[1] && d.fMtHid;
  });
  runCase("failed control setup and connected-bit recovery", [](auto &d) {
    d.fBus.nack = true;
    CHECK(d.publish());
    input(d,{coverState(0x43)});
    input(d,{coverState(0x43)});
    input(d,{coverState(0x03)});
    input(d,{coverState(0x23)});
    input(d,{coverState(0x23)});
    return d.fCommandErrors == 1 && count(d,kCmdKeyboardPower,1) == 2 &&
           count(d,kCmdTouchpad,1) == 2 && !d.fCover.retryPending();
  });
  runCase("first detached report is a verdict, repeated reports are silent", [](auto &d) {
    CHECK(d.publish());
    CHECK(d.attached == -1);
    input(d,{coverState(0),coverState(0)});
    CHECK(d.attached == 0 && d.verdicts == 1);
    input(d,{coverState(0x23)});
    return d.attached == 1 && d.verdicts == 2;
  });
  runCase("wake drain attaches once", [](auto &d) {
    CHECK(d.publish());
    d.fBus.frames.push_back(packet({coverState(0x23)}));
    sleepWake(d);
    return count(d,kCmdTouchpad,1) == 1;
  });
  runCase("closed lid clears both collections and suppresses repeats", [&](auto &d) {
    attach(d);
    input(d,{held,media(0xe9)});
    auto &h = *d.fHid[0];
    d.acceptHall(0,now,"");
    input(d,{held,media(0xe9),two});
    d.acceptHall(1,now,"");
    input(d,{kKeysUp,media(0)});
    return h.reports.size() == 4 && h.reports[2] == Data({5,0,0,0,0,0,0,0,0}) &&
           h.reports[3] == Data({6,0,0}) && h.tickles == 2 && d.fMtSent == 0;
  });
  runCase("missed key-up is still owed when only consumer input resumes", [&](auto &d) {
    attach(d);
    input(d,{held});
    d.fHid[0]->refuse = true;
    d.acceptHall(0,now,"");
    d.acceptHall(1,now,"");
    input(d,{media(0xe9)});
    auto &r = d.fHid[0]->reports;
    return r.size()==4 && r[2]==Data({5,0,0,0,0,0,0,0,0}) && r[3]==Data({6,0xe9,0});
  });
  runCase("unplug with modifiers, media and drag then mouse-only reattach", [&](auto &d) {
    attach(d);
    input(d,{drag,held,media(0xe9)});
    input(d,{coverState(0x22),held,media(0xe9)});
    input(d,{coverState(0x22)});
    input(d,{coverState(0x23),std::array<uint8_t,8>{2,1}});
    auto &r = d.fHid[0]->reports;
    return r.size() == 4 && r[2] == Data({5,0,0,0,0,0,0,0,0}) && r[3] == Data({6,0,0}) &&
           d.fHid[1]->reports.back()[0] == 1 && d.fMtSent == 4;
  });
  runCase("new cover learns its own contact-count convention", [&](auto &d) {
    attach(d);
    input(d,{two,coverState(0x22)});
    input(d,{coverState(0x23)});
    input(d,{contacts(0,0,{{1,500,500},{2,700,500}})});
    auto &r = d.fMtHid->reports;
    return r.size()==5 && r.back().size()==30 && r.back()[15]>>5 == pianotouch::kMtStateStart;
  });
  runCase("trackpad GPU hints: landing, movement after a rest, click; none while it rests, dark or asleep", [&](auto &d) {
    attach(d);
    contactBoosts = 0;
    const auto one = contacts(0,1,{{1,500,500}});
    input(d,{one});
    if (contactBoosts != 1) return false;
    input(d,{two,move});                // inside the 64 ms after the landing
    if (contactBoosts != 1) return false;
    input(d,{kLift});
    now += kLiftWaitMs;
    input(d,{two});                     // a new touch, as soon as the lift is one
    if (contactBoosts != 2) return false;
    now += 150;
    input(d,{two,two});                 // it rests
    if (contactBoosts != 2) return false;
    input(d,{move});                    // then scrolls: the multitouch route
    if (contactBoosts != 3) return false;
    for (int i = 1; i <= 100; ++i) {    // 800 ms of it, slowly
      now += 8;
      const uint16_t y = uint16_t(500 + 2 * i);
      input(d,{contacts(0,2,{{1,550,y},{2,750,y}})});
    }
    if (contactBoosts < 3 + 10 || contactBoosts > 3 + 13) return false;
    now += 150;
    const unsigned scrolled = contactBoosts;
    input(d,{kLift});
    now += 150;
    input(d,{one});                     // one finger: the pointer route
    now += 150;
    input(d,{contacts(0,1,{{1,520,500}})});
    now += 150;
    input(d,{contacts(1,1,{{1,520,500}})});   // a click under a finger that rests
    if (contactBoosts != scrolled + 4) return false;
    now += 150;
    input(d,{kLift});
    now += 150;
    contactBoosts = 2;
    d.releaseAll();
    d.fCover.display(0,now);
    input(d,{two,kLift});
    d.fCover.display(1,now);
    d.fSleepWanted = true;
    input(d,{two,kLift});
    d.fSleepWanted = false;
    input(d,{held,two});
    if (contactBoosts != 2) return false;
    // A palm cancellation ends ContactBoost without asking for a boost, and the next finger asks immediately.
    input(d,{kKeysUp,kLift});
    now += kLiftWaitMs;
    d.liftTick(now);                    // the worker's deadline
    now += 400;
    contactBoosts = 0;
    input(d,{one});
    if (contactBoosts != 1) return false;
    TouchReport palm = kLift;
    palm[2] = 0x01;   // touching without confidence bit 4 -> palm for followed ID 1
    palm[3] = 1;
    palm[26] = 1;
    now += 100;
    input(d,{palm});
    if (contactBoosts != 1) return false;
    input(d,{kLift});
    now += 10;
    input(d,{one});   // within 64 ms of the palm cancel, still treated as a fresh first contact
    return contactBoosts == 2;
  });
  runCase("a tap is sent when its lift has lasted, not for a report without a contact (W-618)", [&](auto &d) {
    attach(d);
    now += 1000;
    auto &clicks = d.fHid[1]->reports;
    auto &frames = d.fMtHid->reports;
    const size_t clicked = clicks.size(), framed = frames.size();
    const auto one = contacts(0,1,{{1,500,500}});
    input(d,{one});
    now += 57;
    input(d,{kLift});
    if (d.fPointer.liftDue() != now + kLiftWaitMs) return false;
    now += 11;
    d.liftTick(now);
    input(d,{two});                     // back, with the second finger
    now += 8;
    input(d,{move});
    d.liftTick(now);
    if (clicks.size() != clicked || frames.size() != framed + 2 || d.fPointer.liftDue()) return false;
    now += 400;
    input(d,{kLift});                   // a scroll's lift waits for nothing
    if (clicks.size() != clicked || d.fPointer.liftDue()) return false;
    now += 1000;
    input(d,{one});
    now += 57;
    input(d,{kLift});
    now += kLiftWaitMs - 1;
    d.liftTick(now);
    if (clicks.size() != clicked) return false;
    d.liftTick(++now);
    if (clicks.size() != clicked + 2 || clicks[clicked][0] != 1 || clicks[clicked + 1][0]) return false;
    now += 1000;
    input(d,{one});
    now += 57;
    input(d,{kLift});
    now += 30;                          // the worker came late: the next report finds the lift first
    input(d,{two});
    return clicks.size() == clicked + 4 && frames.size() > framed + 2;
  });
  runCase("relative mouse GPU hints: movement, wheel and button pre-wake at 64 ms cadence before touchpad reports", [&](auto &d) {
    attach(d);
    contactBoosts = 0;
    using MouseReport = std::array<uint8_t, kMouseBytes>;
    const MouseReport idleMouse{kIdMouse, 0, 0, 0, 0, 0, 0, 0};
    const MouseReport moveMouse{kIdMouse, 0, 4, 0, 0, 0, 0, 0};
    const MouseReport wheelMouse{kIdMouse, 0, 0, 0, 0, 0, 2, 0};
    const MouseReport clickDown{kIdMouse, 1, 0, 0, 0, 0, 0, 0};
    const MouseReport clickUp{kIdMouse, 0, 0, 0, 0, 0, 0, 0};
    input(d,{idleMouse});
    if (contactBoosts != 0) return false;
    input(d,{moveMouse});
    if (contactBoosts != 1) return false;
    now += 20;
    input(d,{moveMouse,wheelMouse});   // throttled inside 64 ms
    if (contactBoosts != 1) return false;
    input(d,{clickDown});              // button change bypasses the 64 ms motion throttle
    if (contactBoosts != 2) return false;
    now += 20;
    input(d,{clickUp});
    if (contactBoosts != 3) return false;
    now += 70;
    input(d,{wheelMouse});
    return contactBoosts == 4;
  });
  runCase("disabled touchpad survives sleep until disconnect", [&](auto &d) {
    attach(d);
    input(d,{drag,held,padState(0)});
    if (d.fHid[0]->reports.size() != 1) return false;
    input(d,{padState(2),drag});
    sleepWake(d);
    input(d,{two,drag});
    input(d,{coverState(0x22)});
    input(d,{coverState(0x23),two});
    return count(d,kCmdTouchpad,1) == 2 && count(d,kCmdTouchpad,0) == 1 && d.fMtSent == 5;
  });
  runCase("explicit pad enable resumes routing without dropping keys", [&](auto &d) {
    attach(d);
    input(d,{padState(0),two});
    input(d,{padState(1),two});
    return d.fMtSent == 1;
  });
  runCase("repeated consumer toggle has one edge per press", [](auto &d) {
    attach(d);
    input(d,{media(0x7c),media(0x7c),media(0),media(0x7c),media(0x7c),media(0)});
    return count(d,kCmdBacklight,0) == 1 && count(d,kCmdBacklight,50) == 2 && d.fHid[0]->reports.size() == 4;
  });
  runCase("Globe descriptor and property only on keyboard", [](auto &d) {
    attach(d);
    IOMemoryDescriptor *desc = nullptr;
    CHECK(!d.fHid[0]->newReportDescriptor(&desc));
    const unsigned bit = fieldBit(desc->bytes,0xff,3);
    delete desc;
    return bit == 8 && d.fHid[0]->vendor && !d.fHid[1]->vendor;
  });
  runCase("Search Globe, navigation, rollover and regional modifiers", [](auto &d) {
    attach(d);
    const uint8_t nav[][2]={{0x50,0x4a},{0x4f,0x4d},{0x52,0x4b},{0x51,0x4e},{0x2a,0x4c}};
    auto &r = d.fHid[0]->reports;
    for (auto &e : nav) {
      const auto n = r.size();
      input(d,{media(0x221),media(0x221),KeyReport{5,4,0,e[0]},media(0),KeyReport{5,4,0,1},kKeysUp});
      if (r.size() != n+4 || r[n][2] != 1 || r[n+1] != Data({5,4,1,e[1],0,0,0,0,0}) ||
          r[n+2] != Data({5,4,0,e[1],0,0,0,0,0}) || r.back()[2]) return false;
    }
    return true;
  });
  runCase("Right Ctrl row held across repeats and late modifier", [](auto &d) {
    attach(d);
    auto &r = d.fHid[0]->reports;
    for (unsigned i=0; i<12; ++i) {
      const uint8_t k = i<10 ? 0x1e + i : 0x2d+i-10;
      const KeyReport down{5,16,0,k}, plain{5,0,0,k};
      input(d,{down,down,plain,kKeysUp,plain,down});
      if (r.size() < 4 || r[r.size()-4][3] != 0x3a+i || r.back()[3] != k) return false;
      input(d,{kKeysUp});
    }
    return true;
  });
  runCase("media row keeps F key after modifier release", [](auto &d) {
    attach(d);
    const uint8_t row[]={0x70,0x6f,0xb6,0xcd,0xb5,0xe2,0xea,0xe9};
    for (unsigned i=0;i<sizeof row;++i) {
      input(d,{KeyReport{5,16},media(row[i]),kKeysUp,media(row[i])});
      auto &r = d.fHid[0]->reports;
      if (r.back() != Data({5,0,0,uint8_t(i<2?0x3a+i:0x3e + i),0,0,0,0,0})) return false;
      input(d,{media(0)});
    }
    return true;
  });
  runCase("gesture never displaces a held sixth key", [](auto &d) {
    attach(d);
    input(d,{KeyReport{5,2,0,4,5,6,7,8,9}});
    uint8_t keys[4][9];
    return d.fKeyFilter.shortcut(0x50,keys) == 0;
  });
  runCase("resting palm ignored, followed palm cancels until all up", [&](auto &d) {
    attach(d);
    input(d,{contacts(0,3,{{1,500,500},{2,700,500},{3,900,500,3}}),move});
    auto &r = d.fMtHid->reports;
    if (r.size()!=2 || r[0].size()!=30 || r[0][15]>>5 != 3 || r[1][15]>>5 != 4) return false;
    input(d,{contacts(0,3,{{1,500,500,3},{2,700,500},{4,900,500}}),two});
    input(d,{kLift,two});
    return r.size()==6 && r[2][15]>>5 == pianotouch::kMtStateLift && r[4].size()==12 && r[5][15]>>5 == 3;
  });
  runCase("one contact per wire ID", [&](auto &d) {
    attach(d);
    input(d,{contacts(0,3,{{1,400,500},{1,500,500},{2,700,500}}),move});
    auto &r = d.fMtHid->reports;
    return r.size()==2 && r[0].size()==30 && r[1].size()==30 && r[0][20]!=r[0][29];
  });
  runCase("same-drain MT clock increases across trajectories", [&](auto &d) {
    attach(d);
    input(d,{two,move});
    input(d,{kLift,two});
    uint32_t last = 0;
    for (auto &b : d.fMtHid->reports) {
      const auto stamp = le32(b.data()+8)>>8;
      if (stamp <= last) return false;
      last = stamp;
    }
    const uint32_t ms0 = (le32(d.fMtHid->reports[0].data()+8)>>8) >> 3;
    const uint32_t ms1 = (le32(d.fMtHid->reports[1].data()+8)>>8) >> 3;
    return last != 0 && ms1 - ms0 >= MtFrameClock::kMinScanMs;
  });
  runCase("coalesced frames after a mid-touch pause pace at 6 ms and count TouchpadPauses", [&](auto &d) {
    attach(d);
    input(d,{two});
    now += 75;
    d.fWaitedMs = 10;   // worker was busy (< half of the 75 ms gap)
    input(d,{move,two});
    auto &r = d.fMtHid->reports;
    if (r.size() != 3) return false;
    const uint32_t ms0 = (le32(r[0].data()+8)>>8) >> 3;
    const uint32_t ms1 = (le32(r[1].data()+8)>>8) >> 3;
    const uint32_t ms2 = (le32(r[2].data()+8)>>8) >> 3;
    now += 80;
    d.fWaitedMs = 70;   // worker slept for the gap: quiet on the line, not busy
    input(d,{kLift});
    now += 500;
    input(d,{two});     // idle gap between touches is not a mid-touch pause
    return ms1 - ms0 == 75 && ms2 - ms1 == MtFrameClock::kMinScanMs && d.pauses == 2 && d.pausesBusy == 1;
  });
  runCase("refused MT start resumes with a start", [&](auto &d) {
    attach(d);
    d.fMtHid->refuse = true;
    input(d,{two,move});
    auto &r = d.fMtHid->reports;
    return d.fMtErrors==1 && r.size()==1 && r[0][15]>>5 == pianotouch::kMtStateStart;
  });
  runCase("failed MT movement releases the delivered set before restart", [&](auto &d) {
    attach(d);
    input(d,{two});
    d.fMtHid->refuse = true;
    input(d,{move,two});
    auto &r = d.fMtHid->reports;
    return r.size()==5 && r[1][15]>>5 == pianotouch::kMtStateLift && r[3].size()==12 &&
           r[4][15]>>5 == pianotouch::kMtStateStart;
  });
  runCase("failed attach write restarts on a usable link without a physical detach", [](auto &d) {
    CHECK(d.publish());
    d.fBus.nack = true;
    input(d,{coverState(0x03)});
    input(d,{coverState(0x03)});
    input(d,{coverState(0x23)});
    input(d,{coverState(0x23)});
    return count(d,kCmdKeyboardPower,1) == 2 && d.fCommandErrors == 1;
  });
  runCase("held Globe and media do not cross a failed link", [](auto &d) {
    attach(d);
    input(d,{media(0x221),KeyReport{5,2,0,4}});
    input(d,{coverState(0x43)});
    input(d,{coverState(0x23),KeyReport{5,0,0,1}});
    auto &r = d.fHid[0]->reports;
    return r.size()==4 && r[2]==Data({5,0,0,0,0,0,0,0,0}) && r[3]==Data({6,0,0});
  });
  // W-434: a cover without a touchpad stops typing after about eight requests without a token.
  coverAuth = 1;
  runCase("a request brings the token service up, and the round ends with the token of this cover's own UID and challenge", [&](auto &d) {
    auto &p = pianodevauth::peer;
    attach(d);
    input(d,{authAsk(1)});
    CHECK(p.starts == 1 && count(d,kAuthInit,'M') == 0);
    input(d,{authAsk(1)});
    d.authTick(now);
    CHECK(p.starts == 1 && count(d,kAuthInit,'M') == 0);
    p.service = AuthService::ready;
    d.authTick(now += 900);
    d.authTick(now += 1);
    CHECK(count(d,kAuthInit,'M') == 1);
    input(d,{authUid()});
    CHECK(count(d,kAuthS3t1,0) == 1 && !p.submits);
    input(d,{authChallenge()});
    CHECK(p.submits == 1 && p.uid[0] == 0x10 && p.uid[15] == 0x1f && p.challenge[0] == 0x90 && p.challenge[15] == 0x90+45);
    p.answered = p.ok = true;
    d.authTick(now += 100);
    const auto &w = d.fBus.last;
    CHECK(w[3] == kChannelAuth && w[7] == kAuthS5t1 && w[8] == 16);
    for (unsigned i = 0; i < 16; ++i) CHECK(w[9+i] == uint8_t(p.uid[i] ^ p.challenge[i]));
    const auto &c = d.fRounds.counters();
    input(d,{held});
    return c.requests == 2 && c.tokens == 1 && !c.unanswered && !c.failed && d.fRounds.lastTokenMs() == now && d.fLastKeyMs == now;
  });
  runCase("a token for a cover that left, or that sleeps, is not sent", [&](auto &d) {
    auto &p = pianodevauth::peer;
    attach(d);
    p.service = AuthService::ready;
    input(d,{authAsk(0x64)});
    input(d,{authUid()});
    input(d,{authChallenge()});
    input(d,{coverState(0)});
    p.answered = p.ok = true;
    d.authTick(now += 5);
    CHECK(d.fBus.last[7] != kAuthS5t1 && d.fRounds.counters().stale == 1);
    input(d,{coverState(0x23)});
    input(d,{authAsk(1)});
    input(d,{authUid()});
    input(d,{authChallenge()});
    d.applyCover(d.fCover.sleep(true,now++),"sleep");
    p.answered = true;
    d.authTick(now += 5);
    return p.submits == 2 && d.fBus.last[7] != kAuthS5t1 && d.fRounds.counters().failed == 1 && !d.fRounds.counters().tokens;
  });
  runCase("a silent cover ends its round after five seconds; a failed service answers nothing more", [&](auto &d) {
    auto &p = pianodevauth::peer;
    attach(d);
    p.service = AuthService::ready;
    input(d,{authAsk(1)});
    d.authTick(now += kAuthRoundMs - 1);
    CHECK(d.fRounds.open());
    d.authTick(now += 1);
    CHECK(!d.fRounds.open() && d.fRounds.counters().failed == 1);
    p.service = AuthService::failed;
    input(d,{authAsk(0x64)});
    return count(d,kAuthInit,'M') == 1 && d.fRounds.counters().unanswered == 2;
  });
  coverAuth = 0;
  runCase("piano-keyboard-auth=0 counts the requests and sends nothing", [&](auto &d) {
    attach(d);
    const auto sent = d.fBus.commands.size();
    for (unsigned i = 0; i < 8; ++i) input(d,{authAsk(i < 2 ? 1 : 0x64)});
    input(d,{authUid()});
    input(d,{authChallenge()});
    d.authTick(now += 9000);
    return d.fBus.commands.size() == sent && d.fRounds.counters().unanswered == 8 && !pianodevauth::peer.starts;
  });
  printf("%u/%u passed, Keys %zu B, Pointer %zu B\n",cases-failed,cases,sizeof(Keys),sizeof(Pointer));
  return failed != 0;
}
