// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpSession.h"
#include "DpuDpSession.h"
#include "../../NativeGopDisplay/GopDpHead.h"
#include "DpAuxEngine.h"
#include "DpConnector.h"
#include "UsbcObservation.h"
#include "PianoUsbcArbiter.h"
#include "PortNotification.h"
#include "gpl-2.0-only/ComboPhy.h"
#include "../../include/tests/PianoUsbcDockCapture.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <vector>
#include <string>
#include <string_view>

using namespace pianodp;

static unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); std::abort(); } } while (0)
#include "../../PianoPower/tests/ChargeBench.h"
#include "../../PianoUsbHost/tests/BoardModel.h"

static bool portStale;   // the port owner's (PianoUsbHost.cpp)
bool piano_port_stale() { return portStale; }

namespace {

// Physical addresses and on-wire values are the fixture's independent register spec.
constexpr uint64_t kAhbIrq = 0xaf54020, kAhbLinkIrq = 0xaf54024;
constexpr uint64_t kAux = 0xaf54200, kFifo = kAux + 0x34, kTrans = kAux + 0x38;
constexpr uint64_t kLink = 0xaf55000, kMain = kLink, kState = kLink + 4, kConfig = kLink + 8, kLane = kLink + 0x38;
constexpr uint64_t kQmp = 0x88e8000, kPll = kQmp + 0x3000, kPhy = kQmp + 0x3c00;
constexpr uint64_t kTxA = kQmp + 0x3400, kTxB = kQmp + 0x3800;
constexpr uint32_t kDone = 0x8, kWrongAddr = 0x40, kTimeout = 0x200, kNackDefer = 0x1000;
constexpr uint32_t kWrongCount = 0x8000, kI2cNack = 0x40000, kI2cDefer = 0x200000, kPhyErr = 0x8000000;
constexpr uint32_t kI2c = 0x100, kGo = 0x200, kNoAddr = 0x400, kMot = 0x800;
constexpr uint32_t kIrqMasks = 0x24924924;

enum class Fault { None, Nack, Defer, WrongAddress, Timeout, NoIrq, Short, WrongCount, Phy,
                   I2cNack, I2cDefer, I2cDeferDone };

struct Transfer {
  uint32_t address;
  unsigned size;
  bool read;
  uint32_t control;
  std::vector<uint8_t> payload;
  uint64_t started;
  bool i2c() const { return control & kI2c; }
  bool mot() const { return control & kMot; }
  bool noAddress() const { return control & kNoAddr; }
};

struct Fake {
  std::map<uint64_t, uint32_t> regs{
    {kQmp + 0, 0x101}, {kQmp + 0x10, 0x4}, {kQmp + 0x1c, 0x30},
    {kPhy + 0x18, 2}, {kAux + 0x30, 0x40},
    {kAux + 0x3c, 0x31}, {kAux + 0x40, 0xa5}, {kAhbIrq, 0x1000005}, {kAhbLinkIrq, 0x5},
  };
  std::map<uint32_t, uint8_t> dpcd;
  std::array<uint8_t, 512> edid{};
  std::deque<Fault> faults;
  std::deque<Fault> statusFaults;
  unsigned lasting = kAuxAttempts, faultTries = 0, addressTries = 0;
  std::deque<Fault> capsFaults; // scripted faults for the 16-byte receiver-caps read only
  std::map<uint32_t, Fault> addressFaults;
  // Sink power model (DPCD 0x600): a sink in D3 that answers only its SET_POWER register until D0 has settled (1 ms), a
  // configurable number of failed D0 writes, and a sink that never leaves D3.
  bool d3Only = false, stuckInD3 = false;
  unsigned powerReadsBeforeNack = UINT32_MAX;
  unsigned wakeWriteFailures = 0;
  unsigned testResponseNacks = 0;
  bool clearTestOnResponse = false;
  bool wakeArmed = false;
  uint64_t wakeAt = 0;
  uint32_t d3Mainlink = UINT32_MAX, d3State = UINT32_MAX;
  std::deque<std::array<uint8_t, 6>> trainingStatus;
  std::vector<Transfer> requests;
  std::vector<std::pair<uint64_t, uint32_t>> stores;
  std::vector<DpResource> gets, puts;
  std::vector<std::pair<uint32_t, unsigned>> links;
  std::vector<uint32_t> states;
  std::array<unsigned, unsigned(DpResource::Count)> votes{};
  std::array<uint64_t, unsigned(DpResource::Count)> readyAt{};
  DpResource failAcquire = DpResource::Count, failReady = DpResource::Count;
  uint64_t failRegister = 0, us = 0, irqAt = 0;
  uint64_t pllAt = 0, phyAt = 0;
  uint32_t failRegisterValue = 0;
  unsigned claimAttempts = 0, claimCount = 0, unclaimCount = 0;
  unsigned reads = 0, resets = 0;
  bool zeroCaps = false;
  unsigned statusReads = 0, dropHpdAt = 0, capsDelays = 0, dropCapsAt = 0;
  size_t storesAtDrop = 0, requestsAtDrop = 0;
  DpTrainingHpd *trainingHpd = nullptr;
  // The port's owner: the real PHY arbitration, when the test has one.
  pianousbhost::ComboPhy<boardmodel::Hal> *owner = nullptr;
  void (*replug)(Fake &) = nullptr;
  PortEvent unplug{};
  bool claimed = false, allowClaim = true, phyClocked = true, failRelease = false;
  bool txStarted = false, rxReading = false, ddcOpen = false, readingDdc = false;
  bool forceFallback = false, requireAdjust = false, phyIrqSampled = false;
  bool dropDuringPllWait = false;
  bool holdIdle = false, holdMainlink = false;
  // SM8750's QMP window: 8-bit registers, a 32-bit load returns the byte in all four lanes (D1 survey: DP_COM mode 01010101,
  // pd_ctl 78787878), a store keeps the low byte.
  bool byteLanes = false;
  static bool qmpWindow(uint64_t reg) { return reg >= kQmp && reg < kQmp + 0x4000; }
  uint32_t qmpMask() const { return byteLanes ? 0xffu : ~0u; }
  uint8_t segment = 0, offset = 0;
  uint32_t pendingIrq = 0, statusWord = 0, activeHz = 0;
  unsigned irqClearStep = 0, rxPosition = 0;
  std::vector<uint8_t> tx, rx;
  DpAuxEngine *other = nullptr;
  PortEvent reenter{};

  Fake()
  {
    dpcd[0] = 0x14;
    dpcd[1] = 0x1e; // Sink asks for HBR3. The source starts at HBR2.
    dpcd[2] = 0xc4;
    const uint8_t header[] = {0, 255, 255, 255, 255, 255, 255, 0};
    std::copy(std::begin(header), std::end(header), edid.begin());
    edid[126] = 3;
    for (unsigned b = 1; b < 4; ++b) {
      for (unsigned i = 0; i < 127; ++i) edid[128 * b + i] = uint8_t(3 * i + b);
    }
    for (unsigned b = 0; b < 4; ++b) {
      uint8_t sum = 0;
      for (unsigned i = 0; i < 127; ++i) sum += edid[128 * b + i];
      edid[128 * b + 127] = uint8_t(-sum);
    }
  }

  static Fake &self(void *ctx) { return *static_cast<Fake *>(ctx); }
  DpComboOps ops()
  {
    return {
      {this, [](void *ctx, uint64_t reg) { return self(ctx).read(reg); },
             [](void *ctx, uint64_t reg, uint32_t value) { self(ctx).write(reg, value); },
             [](void *ctx, unsigned delay) { self(ctx).delay(delay); }},
      [](void *ctx, bool on, uint8_t lanes, bool flip) { return self(ctx).phy(on, lanes, flip); },
      [](void *ctx) { return self(ctx).claimed && self(ctx).phyClocked; },
      [](void *ctx, DpResource resource, uint32_t hz) { return self(ctx).acquire(resource, hz); },
      [](void *ctx, DpResource resource) { return self(ctx).ready(resource); },
      [](void *ctx, DpResource resource) {
        if (self(ctx).failRelease) return false;
        if (self(ctx).votes[unsigned(resource)]) self(ctx).release(resource);
        return true;
      },
    };
  }

  void delay(unsigned interval)
  {
    us += interval;
    // The receiver-caps window: HPD (the route) is lost during the Nth wait between two caps reads.
    if (interval == kSinkCapsRetryUs && zeroCaps) dpcd[0] = 0x14;
    if (interval == kSinkCapsRetryUs && ++capsDelays == dropCapsAt) {
      trainingHpd->observe(unplug);
      dropCapsAt = 0;
    }
    if (dropDuringPllWait && pllAt) {
      CHECK(regs[kPhy + 0x10] == 0x09);
      if (replug) replug(*this);
      else trainingHpd->observe(unplug);
      dropDuringPllWait = false;
    }
    if (!dropHpdAt || statusReads != dropHpdAt) return;
    CHECK(regs[kTrans] & kGo);
    CHECK(regs[kTxA + 0x14] != 0 && (dpcd[0x103] & 3) != 0);
    if (replug) replug(*this);
    else trainingHpd->observe(unplug);
    storesAtDrop = stores.size();
    requestsAtDrop = requests.size();
    dropHpdAt = 0;
  }

  // piano_port_phy: the owner has the supplies, domain, clocks and DP_COM ready, or says no; taking it back never fails.
  bool phy(bool on, uint8_t lanes, bool flip)
  {
    if (!on) {
      CHECK(claimed && regs[kPhy + 0x18] == 2);
      CHECK(std::none_of(votes.begin(), votes.end(), [](unsigned v) { return v; }));
      if (owner) owner->off(pianousbhost::kPhyDisplay);
      claimed = false;
      ++unclaimCount;
      return true;
    }
    CHECK(!claimed && (lanes == 4 || lanes == 2));
    ++claimAttempts;
    if (!allowClaim || (owner && !owner->on(pianousbhost::kPhyDisplay, lanes == 4, flip))) return false;
    ++claimCount;
    claimed = true;
    regs[kQmp] = lanes == 4 ? 2 : 3;
    regs[kQmp + 0x10] = flip ? 3 : 2;
    if (other) CHECK(!other->hpd(reenter));
    return true;
  }

  bool acquire(DpResource resource, uint32_t hz)
  {
    CHECK(claimed);
    if (resource == failAcquire) return false;
    const auto i = unsigned(resource);
    CHECK(votes[i]++ == 0);
    gets.push_back(resource);
    readyAt[i] = us + 500;
    if (resource == DpResource::LinkClocks) {
      CHECK(hz == 162000000 || hz == 270000000 || hz == 540000000 || hz == 810000000);
      CHECK(regs[kPhy + 0x18] != 2 && us >= phyAt);
      activeHz = hz;
    } else CHECK(!hz);
    return true;
  }

  bool ready(DpResource resource) const
  {
    const auto i = unsigned(resource);
    return resource != failReady && votes[i] && us >= readyAt[i];
  }

  void release(DpResource resource)
  {
    const auto i = unsigned(resource);
    CHECK(claimed && votes[i]-- == 1);
    if (resource == DpResource::AuxClocks) {
      CHECK(regs[kPhy + 0x18] == 2);
      CHECK(!(regs[kMain] & 1));
    }
    if (resource == DpResource::LinkClocks) CHECK(!(regs[kMain] & 1));
    if (resource == DpResource::AuxClocks) CHECK(regs[kAux + 0x30] == 0x40);
    puts.push_back(resource);
  }

  void checkGate(uint64_t reg) const
  {
    if (reg >= kAux && reg < kLink)
      CHECK(ready(DpResource::AuxClocks));
    else if (reg == kAhbIrq)
      CHECK(ready(DpResource::AuxClocks));
    else if (reg == kAhbLinkIrq || (reg >= kLink && reg < kLink + 0x1000))
      CHECK(ready(DpResource::LinkClocks));
    else
      CHECK(reg >= kQmp + 0x3000 && reg < kQmp + 0x4000 && claimed && phyClocked);   // the display's half, and only while lent
  }

  uint32_t read(uint64_t reg)
  {
    const uint32_t word = readWord(reg);
    return byteLanes && qmpWindow(reg) ? (word & 0xff) * 0x01010101u : word;
  }

  uint32_t readWord(uint64_t reg)
  {
    checkGate(reg);
    ++reads;
    if (reg == kAhbIrq && pendingIrq && us >= irqAt) {
      regs[reg] |= pendingIrq;
      pendingIrq = 0;
    }
    if (reg == kAux + 0x44) return statusWord;
    if (reg == kAux + 0xbc) {
      phyIrqSampled = true;
      irqClearStep = 0;
    }
    if (reg == kFifo) {
      CHECK(rxReading && !(regs[kTrans] & kGo));
      if (rxPosition >= rx.size()) return 0x00ff0000;
      const unsigned pos = rxPosition++;
      return (uint32_t(rx[pos]) << 8) | (pos ? (pos - 1) << 16 : 0);
    }
    if (reg == failRegister) return failRegisterValue;
    if (reg == kPll + 0x2f0) return pllAt && us >= pllAt ? 1 : 0;
    if (reg == kPll + 0x2c8) return pllAt && us >= pllAt + 500 ? 3 : 0;
    if (reg == kPhy + 0xe4) return phyAt && us >= phyAt ? 3 : 0;
    if (reg == kLink + 0x40) {
      const uint32_t state = regs[kState];
      return state == 0x80 ? 1 : (state & 0xf) << 3;
    }
    return regs[reg];
  }

  void write(uint64_t reg, uint32_t value)
  {
    if (byteLanes && qmpWindow(reg)) value &= 0xff;
    checkGate(reg);
    stores.emplace_back(reg, value);
    if (reg == kAhbIrq || reg == kAhbLinkIrq) {
      const uint32_t acks = (value & (kIrqMasks >> 1)) >> 1;
      CHECK(reg == kAhbIrq ? !(acks & 0x1000001) : !(acks & 1));
      regs[reg] = (regs[reg] & ~(kIrqMasks | acks)) | (value & kIrqMasks);
      return;
    }
    if (reg == kFifo) {
      if (value == 0x80000001) {
        CHECK(!(regs[kTrans] & kGo) && !rx.empty());
        rxReading = true;
        rxPosition = 0;
        return;
      }
      CHECK(!(value & ~0x8000ff00u));
      if (value >> 31) {
        tx.clear();
        txStarted = true;
      }
      CHECK(txStarted);
      tx.push_back(uint8_t(value >> 8));
      return;
    }
    if (reg == kAux + 0x4c) {
      constexpr uint32_t clear[] = {0x1f, 0x9f, 0};
      CHECK(phyIrqSampled && irqClearStep < 3 && value == clear[irqClearStep++]);
      if (irqClearStep == 3) phyIrqSampled = false;
    }
    if (reg == kAux + 0x30 && (value & 2)) {
      ++resets;
      pendingIrq = 0;
    }
    if (reg == kPhy + 0x18 && value == 2) pllAt = phyAt = 0;
    if (reg == kPll + 0x118) {
      CHECK(value == 0x20 && regs[kPhy + 0x10] == 0x09);
      pllAt = us + 500;
    }
    if (reg == kPhy + 0x10 && value == 0x19) {
      CHECK(pllAt && us >= pllAt);
      phyAt = us + 500;
    }
    if (reg == kState && value) {
      CHECK(regs[kMain] & 1);
      states.push_back(value);
      if (value == 0x100 && !holdIdle) regs[kAhbLinkIrq] |= 8;
    }
    if (reg == kTrans && (value & kGo)) {
      CHECK(regs[kTrans] == 0 && irqClearStep == 3 && (regs[kAux + 0x30] & 1));
      irqClearStep = 0;
      complete(value);
    }
    if (reg == kMain && !(value & 1) && holdMainlink) return;
    regs[reg] = value;
  }

  void complete(uint32_t control)
  {
    CHECK(txStarted && !pendingIrq && tx.size() >= 4 && tx.size() <= 20 && !(tx[0] & 0xe0));
    txStarted = rxReading = false;
    Transfer req{(uint32_t(tx[0] & 0xf) << 16) | (uint32_t(tx[1]) << 8) | tx[2],
                 unsigned(tx[3]) + 1, bool(tx[0] & 0x10), control, {tx.begin() + 4, tx.end()}, us};
    CHECK(req.size <= 16 && req.payload.size() == (req.read ? 0 : req.size));
    requests.push_back(req);
    rx.clear();
    rx.push_back(0);
    const bool statusRead = !req.i2c() && req.read && req.address == 0x202;
    if (statusRead) ++statusReads;
    const bool capsRead = !req.i2c() && req.read && req.address == 0 && req.size == 16;
    auto &script = statusRead && !statusFaults.empty() ? statusFaults
                   : capsRead && !capsFaults.empty() ? capsFaults : faults;
    Fault fault = script.empty() ? Fault::None : script.front();
    // A fault of the status or the caps lasts for LASTING tries: the whole access, unless a test says less.
    if (!script.empty() && (&script == &faults || fault == Fault::None || ++faultTries == lasting)) {
      script.pop_front();
      faultTries = 0;
    }
    if (!req.i2c()) {
      const auto it = addressFaults.find(req.address);
      if (it != addressFaults.end()) {
        fault = it->second;
        if (++addressTries == kAuxAttempts) {
          addressFaults.erase(it);
          addressTries = 0;
        }
      }
      if (req.address == 0x600 && req.read && powerReadsBeforeNack != UINT32_MAX) {
        if (powerReadsBeforeNack) --powerReadsBeforeNack;
        else fault = Fault::Nack;
      }
      if (d3Only && req.address != 0x600 && !(wakeArmed && us >= wakeAt)) fault = Fault::Nack;
      if (d3Only && req.address == 0x600 && !req.read && wakeWriteFailures) {
        --wakeWriteFailures;
        fault = Fault::Nack;
      }
    }
    if (!req.i2c() && !req.read && req.address == 0x260 && testResponseNacks) {
      --testResponseNacks;
      fault = Fault::Nack;
    }
    if (statusRead && statusReads == dropHpdAt) fault = Fault::NoIrq;
    pendingIrq = kDone;
    irqAt = us + 100;
    statusWord = 0xba000000 | unsigned(fault);
    switch (fault) {
      case Fault::Nack: pendingIrq = kNackDefer; rx[0] = 0x10; return;
      case Fault::Defer: pendingIrq = kNackDefer; rx[0] = 0x20; return;
      case Fault::WrongAddress: pendingIrq = kWrongAddr; return;
      case Fault::Timeout: pendingIrq = kTimeout; return;
      case Fault::NoIrq: pendingIrq = 0; return;
      case Fault::WrongCount: pendingIrq = kWrongCount | kDone; return;
      case Fault::Phy: pendingIrq = kPhyErr | kDone; return;
      case Fault::I2cNack: pendingIrq = kI2cNack; return;
      case Fault::I2cDefer: pendingIrq = kI2cDefer; return;
      case Fault::I2cDeferDone: pendingIrq = kI2cDefer | kDone; return;
      case Fault::Short:
      case Fault::None: break;
    }
    if (req.i2c()) ddc(req);
    else native(req);
    if (fault == Fault::Short) {
      CHECK(req.read && rx.size() > 1);
      rx.pop_back();
    }
  }

  void ddc(const Transfer &req)
  {
    if (req.read) {
      CHECK(req.address == 0x50 && req.size == 16 && ddcOpen);
      CHECK(req.noAddress() == readingDdc);
      const unsigned base = 256 * segment + offset;
      CHECK(base + req.size <= edid.size());
      rx.insert(rx.end(), edid.begin() + base, edid.begin() + base + req.size);
      offset = uint8_t(offset + req.size);
      readingDdc = true;
    } else {
      CHECK(!req.noAddress() && req.size == 1);
      if (req.address == 0x30) {
        CHECK(req.mot() && !ddcOpen);
        segment = req.payload[0];
      } else {
        CHECK(req.address == 0x50);
        offset = req.payload[0];
      }
      readingDdc = false;
    }
    ddcOpen = req.mot();
    if (!ddcOpen) segment = 0;
  }

  void native(const Transfer &req)
  {
    CHECK(!req.noAddress() && !req.mot());
    if (!req.read) {
      if (clearTestOnResponse && req.address == 0x260) dpcd[0x201] &= ~kDpAutomatedTestRequest;
      if (d3Only && req.address == 0x600 && req.size == 1) {
        if (stuckInD3) return; // the write is acknowledged but the sink stays in D3
        const uint8_t state = req.payload[0] & 7;
        if (state == kDpSetPowerD3) {
          d3Mainlink = regs[kMain];
          d3State = regs[kState];
        }
        for (unsigned i = 0; i < req.size; ++i) dpcd[req.address + i] = req.payload[i];
        if (state == kDpSetPowerD0) {
          wakeArmed = true;
          wakeAt = us + 1000; // the DP 1.1 1 ms wake-up time the reference sleeps before the sink answers
        }
        return;
      }
      for (unsigned i = 0; i < req.size; ++i) dpcd[req.address + i] = req.payload[i];
      if (req.address == 0x100) {
        CHECK(req.size == 2 && (regs[kMain] & 1));
        const unsigned lanes = req.payload[1] & 0x1f;
        CHECK(activeHz == req.payload[0] * 27000000u);
        CHECK(((regs[kConfig] >> 4) & 3) + 1 == lanes);
        links.emplace_back(activeHz, lanes);
      }
      if (req.address == 0x102 && req.payload[0]) {
        const unsigned pattern = req.payload[0] & 0xf;
        CHECK(regs[kState] == (1u << (pattern == 7 ? 3 : pattern - 1)));
      }
      return;
    }
    if (req.address == 0x202 && req.size == 6) {
      if (!trainingStatus.empty()) {
        const auto &status = trainingStatus.front();
        rx.insert(rx.end(), status.begin(), status.end());
        trainingStatus.pop_front();
        return;
      }
      const unsigned pattern = dpcd[0x102] & 0xf;
      const unsigned lanes = dpcd[0x101] & 0x1f;
      const bool cr = pattern == 1;
      const bool recovery = !(forceFallback && activeHz >= 540000000) &&
                            (!requireAdjust || (dpcd[0x103] & 3));
      const bool eq = !cr && (!forceFallback || (activeHz == 162000000 && lanes == 2));
      const uint8_t lane = recovery ? (eq ? 7 : 1) : 0;
      dpcd[0x202] = uint8_t(lane | (lanes > 1 ? lane << 4 : 0));
      dpcd[0x203] = lanes == 4 ? uint8_t(lane | (lane << 4)) : 0;
      dpcd[0x204] = eq ? 1 : 0;
      dpcd[0x206] = requireAdjust ? 0x5 : 0; // swing 1 and pre-emphasis 1
    }
    for (unsigned i = 0; i < req.size; ++i) rx.push_back(dpcd[req.address + i]);
    if (req.address <= 0x204 && req.address + req.size > 0x204) dpcd[0x204] &= ~0x80;
  }
};

PortEvent event(unsigned pin, bool reversed, bool hpd = true)
{
  // Build the production PAN message so the event goes through the D2 decoder.
  uint8_t pan[32]{};
  pan[0] = 0x0c;
  pan[1] = 0x80;
  pan[8] = 0x16;
  pan[10] = 1;
  pan[11] = 0xff;
  pan[13] = reversed;
  pan[14] = (pin == 3 || pin == 5) ? 2 : 3;
  pan[20] = uint8_t(pin | (hpd ? 0x40 : 0));
  return decodePortEvent(pan, sizeof pan);
}

void checkUsbRestored(const Fake &f, const DpComboPhy &combo)
{
  CHECK(!f.claimed && combo.mode() == DpComboMode::UsbOnly);
  CHECK(f.claimCount == f.unclaimCount);
  CHECK(f.gets.size() == f.puts.size());
  CHECK(f.regs.at(kPhy + 0x18) == 0x02 && f.regs.at(kAux + 0x30) == 0x40);
  CHECK(f.regs.at(kAhbIrq) == 0x1000005 && f.regs.at(kAhbLinkIrq) == 5);
  CHECK(f.regs.at(kAux + 0x3c) == 0x31 && f.regs.at(kAux + 0x40) == 0xa5);
}

void testRoutes()
{
  for (unsigned pin : {3u, 4u, 5u, 6u}) {
    for (bool reversed : {false, true}) {
      Fake f;
      const bool four = pin == 3 || pin == 5;
      f.requireAdjust = true;
      if (pin == 5) f.dpcd[3] = 0x80; // TPS4.
      if (pin == 6) f.dpcd[2] &= ~0x40; // TPS2.
      DpComboPhy combo(f.ops());
      DpAuxEngine engine(2, combo), second(2, combo);
      f.other = &second;
      f.reenter = event(pin, reversed);
      CHECK(engine.hpd(f.reenter));
      CHECK(combo.mode() == (four ? DpComboMode::Dp4LaneOnly : DpComboMode::Usb3PlusDp2Lane));
      CHECK(f.regs[kQmp] == (four ? 2u : 3u) && f.regs[kQmp + 0x10] == (reversed ? 3u : 2u));
      CHECK(f.regs[kPhy + 0x1c] == (reversed ? 0x4cu : 0x5cu));
      const size_t stores = f.stores.size();
      CHECK(engine.hpd(f.reenter) && !second.hpd(f.reenter) && f.stores.size() == stores);

      const auto trained = engine.train();
      CHECK(trained.status == DpTrainStatus::Trained && trained.attempts == 1);
      CHECK(trained.link.rateKhz == 810000 && trained.link.lanes == (four ? 4u : 2u));
      CHECK(f.regs[kPhy + 0x18] == (four ? 0x7du : reversed ? 0x6du : 0x75u));
      CHECK(f.regs[kPhy + 0x70] == 0 && f.regs[kLane] == 0xe4);
      CHECK(f.regs[kConfig] == (four ? 0x4177u : 0x4157u));
      CHECK(f.regs[kMain] == 0x2000001 && f.regs[kState] == 0 && f.dpcd[0x102] == 0);
      CHECK(f.states == (std::vector<uint32_t>{1, pin == 5 ? 8u : pin == 6 ? 2u : 4u}));
      DpQmpPhySettings settings;
      CHECK(lookupDpQmpPhy(kDpHbr3Khz, {1, 1}, settings));
      for (uint64_t bank : {kTxA, kTxB}) {
        CHECK(f.regs[bank + 0x14] == (settings.swing | 0x20u));
        CHECK(f.regs[bank + 0x0c] == (settings.preemphasis | 0x20u));
      }

      CHECK(engine.sendVideo() && f.regs[kState] == 0x80);
      CHECK(engine.hpd(event(pin, reversed, false)));
      CHECK(f.states.back() == 0x100 && f.regs[kState] == 0 && !(f.regs[kMain] & 1));
      checkUsbRestored(f, combo);
      const size_t after = f.stores.size();
      CHECK(engine.hpd(event(pin, reversed, false)) && f.stores.size() == after);
    }
  }
}

void testAux()
{
  Fake f;
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  CHECK(engine.hpd(event(4, false)));
  constexpr uint32_t addr = 0xa1234;
  const std::array<uint8_t, 16> payload{0x10, 0xaa, 0xff, 0xab, 0x6e};
  CHECK(engine.auxWrite(addr, payload.data(), payload.size()) == DpAuxStatus::Ack);
  CHECK(f.requests.back().address == addr && f.requests.back().size == 16 && !f.requests.back().read);
  std::array<uint8_t, 16> output{};
  f.faults = {Fault::Defer, Fault::Defer};
  CHECK(engine.auxRead(addr, output.data(), output.size()) == DpAuxStatus::Ack);
  CHECK(output == payload && f.requests.size() == 4 && engine.lastAuxStatus() == 0xba000000);
  for (const auto test : {
           std::pair{Fault::Defer, DpAuxStatus::Defer}, std::pair{Fault::Nack, DpAuxStatus::Nack},
           std::pair{Fault::WrongAddress, DpAuxStatus::Nack}, std::pair{Fault::Timeout, DpAuxStatus::Timeout},
           std::pair{Fault::NoIrq, DpAuxStatus::Timeout}, std::pair{Fault::Short, DpAuxStatus::ShortTransfer},
           std::pair{Fault::WrongCount, DpAuxStatus::ShortTransfer}, std::pair{Fault::Phy, DpAuxStatus::IoError}}) {
    f.faults.assign(kAuxAttempts, test.first);
    const size_t before = f.requests.size();
    const uint64_t start = f.us;
    output.fill(0xee);
    CHECK(engine.auxRead(addr, output.data(), output.size()) == test.second);
    CHECK(f.requests.size() - before == kAuxAttempts && f.faults.empty());
    if (test.first == Fault::NoIrq) CHECK(f.us - start == kAuxAttempts * 251000 + (kAuxAttempts - 1) * kAuxRetryUs);
    CHECK(std::all_of(output.begin(), output.end(), [](uint8_t b) { return b == 0xee; }));
  }
  CHECK(f.resets == 2 * kAuxAttempts);
  f.faults = {Fault::Defer, Fault::Timeout, Fault::Nack, Fault::Phy};   // a dock that starts up: any of them may be a "not yet"
  CHECK(engine.auxWrite(addr, payload.data(), payload.size()) == DpAuxStatus::Ack);
  const size_t before = f.stores.size();
  CHECK(engine.auxRead(0xfffff, output.data(), 2) == DpAuxStatus::IoError);
  CHECK(engine.auxRead(addr, output.data(), 17) == DpAuxStatus::IoError);
  CHECK(engine.auxRead(addr, output.data(), 0) == DpAuxStatus::IoError);
  CHECK(engine.auxWrite(addr, nullptr, 1) == DpAuxStatus::IoError && f.stores.size() == before);
  CHECK(engine.close());
  checkUsbRestored(f, combo);
}

void testEdid()
{
  Fake f;
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  CHECK(engine.hpd(event(3, false)));
  std::array<uint8_t, 512> output{};
  size_t length = 0;
  CHECK(engine.readEdid(output.data(), output.size(), length) == DpEdidRead::Ok);
  CHECK(length == 512 && output == f.edid && !f.ddcOpen);
  CHECK(f.requests.size() == 38);
  size_t i = 0;
  for (unsigned block = 0; block < 4; ++block) {
    if (block >= 2) {
      const auto &segment = f.requests[i++];
      CHECK(segment.i2c() && segment.address == 0x30 && segment.mot() && segment.payload == std::vector<uint8_t>{1});
    }
    const auto &offset = f.requests[i++];
    CHECK(offset.i2c() && offset.address == 0x50 && offset.mot() && offset.payload[0] == (block % 2) * 128);
    for (unsigned chunk = 0; chunk < 8; ++chunk) {
      const auto &read = f.requests[i++];
      CHECK(read.i2c() && read.read && read.address == 0x50 && read.size == 16);
      CHECK(read.noAddress() == (chunk != 0) && read.mot() == (chunk != 7));
    }
  }

  f.faults = {Fault::None, Fault::None, Fault::I2cDefer};
  CHECK(engine.readEdid(output.data(), output.size(), length) == DpEdidRead::Ok && output == f.edid && !f.ddcOpen);
  for (Fault fault : {Fault::I2cNack, Fault::I2cDeferDone, Fault::Short, Fault::Timeout}) {
    f.faults = {Fault::None, fault};
    const size_t start = f.requests.size();
    CHECK(engine.readEdid(output.data(), output.size(), length) == DpEdidRead::Ok && output == f.edid && !f.ddcOpen);
    CHECK(f.requests.size() == start + 3 + 38 && !f.requests[start + 2].mot());
  }
  CHECK(engine.readEdid(output.data(), 127, length) == DpEdidRead::InvalidBuffer && !length);
  CHECK(engine.readEdid(output.data(), 128, length) == DpEdidRead::Ok && length == 128);
  f.edid[511] ^= 3;
  CHECK(engine.readEdid(output.data(), output.size(), length) == DpEdidRead::Ok && length == 512 && output == f.edid);
  CHECK(engine.close());
}

void testFallback()
{
  Fake f;
  f.forceFallback = true;
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  CHECK(engine.hpd(event(3, true)));
  const auto trained = engine.train();
  CHECK(trained.status == DpTrainStatus::Trained && trained.attempts == 8);
  const std::vector<std::pair<uint32_t, unsigned>> expected{
    {810000000, 4}, {540000000, 4}, {270000000, 4}, {162000000, 4},
    {810000000, 2}, {540000000, 2}, {270000000, 2}, {162000000, 2},
  };
  CHECK(f.links == expected && trained.link.rateKhz == 162000 && trained.link.lanes == 2);
  CHECK(f.regs[kPhy + 0x18] == 0x6d && f.regs[kPhy + 0x70] == 1);
  CHECK(engine.hpd(event(3, true, false)));
  checkUsbRestored(f, combo);
  f.forceFallback = false;
  f.dpcd[2] = 0xc1;
  CHECK(engine.hpd(event(4, false)));
  const auto singleLane = engine.train();
  CHECK(singleLane.status == DpTrainStatus::Trained && singleLane.link.lanes == 1);
  CHECK(f.regs[kPhy + 0x18] == 0x75 && f.regs[kTxB + 0x58] == 0x13);
  CHECK(engine.close());
  checkUsbRestored(f, combo);
}

void testRollback()
{
  for (DpResource resource : {DpResource::AuxClocks, DpResource::LinkClocks}) {
    for (bool noVote : {false, true}) {
      Fake f;
      (noVote ? f.failAcquire : f.failReady) = resource;
      DpComboPhy combo(f.ops());
      DpAuxEngine engine(2, combo);
      const bool linkResource = resource == DpResource::LinkClocks;
      CHECK(engine.hpd(event(3, false)) == linkResource);
      if (linkResource) CHECK(engine.train().status == DpTrainStatus::PhyError);
      CHECK(engine.close());
      CHECK(std::count(f.puts.begin(), f.puts.end(), resource) == (noVote ? 0 : 1));
      checkUsbRestored(f, combo);
    }
  }
  for (const auto fault : {std::pair{kPll + 0x2f0, 0u}, std::pair{kPll + 0x2c8, 0u},
                           std::pair{kPll + 0x2c8, 1u}, std::pair{kPhy + 0xe4, 1u},
                           std::pair{kLink + 0x40, 0u}}) {
    Fake f;
    f.failRegister = fault.first;
    f.failRegisterValue = fault.second;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    CHECK(engine.hpd(event(3, false)));
    CHECK(engine.train().status == DpTrainStatus::PhyError);
    checkUsbRestored(f, combo);
  }
  {
    Fake f;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo), next(2, combo);
    CHECK(engine.hpd(event(3, false)));
    f.failRelease = true;
    CHECK(!engine.close() && f.claimed && f.regs[kPhy + 0x18] == 2);
    CHECK(!next.hpd(event(4, true)));
    f.failRelease = false;
    CHECK(engine.close());
    CHECK(next.hpd(event(4, true)) && next.hpd(event(3, true)) && next.close());
    checkUsbRestored(f, combo);
  }
  {
    // The PHY's clocks went away under the link: nothing is written to it, and it is given back once they run again.
    Fake f;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    CHECK(engine.hpd(event(3, false)));
    f.phyClocked = false;
    CHECK(!engine.close() && f.claimed && engine.restorePending());
    f.phyClocked = true;
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
}

void testDefaultOff()
{
  for (unsigned level : {0u, 1u, 2u}) {
    Fake f;
    f.allowClaim = level <= 1;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(level, combo);
    CHECK(!engine.hpd(event(3, false)));
    CHECK(!engine.hpd(event(4, true)));
    uint8_t value = 0;
    std::array<uint8_t, 128> edid{};
    size_t length = 1;
    CHECK(engine.readEdid(edid.data(), edid.size(), length) == DpEdidRead::AuxError && !length);
    CHECK(engine.auxRead(0, &value, 1) == DpAuxStatus::IoError);
    CHECK(engine.auxWrite(0, &value, 1) == DpAuxStatus::IoError);
    CHECK(engine.train().status == DpTrainStatus::AuxError && !engine.sendVideo() && !engine.pushIdle());
    CHECK(engine.close());
    CHECK(f.stores.empty() && f.gets.empty() && !f.reads && !f.claimCount);
    CHECK(f.claimAttempts == (level <= 1 ? 0u : 2u));
  }
}

void sealEdid(uint8_t *block)
{
  uint8_t sum = 0;
  for (unsigned i = 0; i < 127; ++i) sum += block[i];
  block[127] = uint8_t(-sum);
}

void prepareEdid(Fake &f, unsigned blocks)
{
  f.edid.fill(0);
  constexpr uint8_t header[] = {0, 255, 255, 255, 255, 255, 255, 0, 0x52, 0x74};
  std::copy(std::begin(header), std::end(header), f.edid.begin());
  f.edid[18] = 1;
  f.edid[19] = blocks == 1 ? 3 : 4;
  f.edid[20] = 0xa5;
  f.edid[24] = 2;
  // 1920x1080, 148.5 MHz, separate positive sync.
  constexpr uint8_t dtd[] = {0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0, 0, 0, 0, 0, 0, 0x1e};
  std::copy(std::begin(dtd), std::end(dtd), f.edid.begin() + 54);
  f.edid[126] = uint8_t(blocks - 1);
  sealEdid(f.edid.data());
  for (unsigned block = 1; block < blocks; ++block) {
    // Basic audio, underscan, YCbCr 4:4:4 and a 2-channel LPCM SAD.
    constexpr uint8_t cta[] = {2, 3, 8, 0xe0, 0x23, 0x09, 0x07, 0x07};
    uint8_t *start = f.edid.data() + 128 * block;
    std::copy(std::begin(cta), std::end(cta), start);
    sealEdid(start);
  }
}

void testTrainingDiscovery()
{
  for (unsigned blocks : {1u, 2u, 3u}) {
    Fake f;
    prepareEdid(f, blocks);
    // Advertised extended receiver caps supersede the older base caps.
    f.dpcd[0] = 0x12;
    f.dpcd[14] = 0x80;
    f.dpcd[0x2200] = 0x14;
    f.dpcd[0x2201] = 0x1e;
    f.dpcd[0x2202] = blocks >= 2 ? 0xc4 : 0x84;
    f.dpcd[0x2203] = blocks == 3 ? 0x81 : 1;
    f.dpcd[0x220e] = 1;
    f.trainingStatus = {
      {0, 0, 0, 0, 0x10},         // lane 1 requests swing 1
      {0x11, 1, 0, 0, 0xc0, 0x20}, // lanes 1/3 request pre 3 / swing 2 (clamp pre to 1)
      {0x11, 1, 0, 0, 0xc0, 0x30}, // lanes 1/3 request pre 3 / swing 3 (clamp pre to 0)
      {0x11, 0x11},         // CR done on all four lanes
      {0x77, 0x37, 1, 0, 3}, // EQ lacks lane 3 symbol lock
      {0x77, 0x77, 0, 0, 3}, // EQ lacks interlane alignment
      {0x77, 0x77, 1},        // EQ done
    };
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(3, true);
    const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
    CHECK(result.caps.revision == 0x14 && result.caps.extendedCapsPresent && result.caps.maxRateKhz == 810000);
    CHECK(result.caps.maxLanes == 4 && result.caps.enhancedFraming && result.caps.downspread);
    CHECK(result.caps.tps3 == (blocks >= 2) && result.caps.tps4 == (blocks == 3));
    CHECK(result.edid.extensionCount == blocks - 1 && result.edid.modeCount == 1 && result.edid.digitalInput);
    CHECK(result.edid.basicAudio == (blocks > 1) && result.edid.audioDataBlock == (blocks > 1));
    CHECK(result.edid.hasAudio() == (blocks > 1) && result.edid.ycbcr444 == (blocks > 1) && !result.edid.ycbcr422);
    const auto &timing = result.edid.modes[0].timing;
    CHECK(timing.pixelKhz == 148500 && timing.hActive == 1920 && timing.vActive == 1080);
    // Power-up stage first (revision probe, SET_POWER D0 write/read-back), then the base and extended caps reads.
    CHECK(f.requests[0].address == 0 && f.requests[0].size == 1 && f.requests[1].address == 0x600);
    CHECK(f.requests[4].address == 0 && f.requests[4].size == kDpReceiverCapBytes &&
          f.requests[5].address == 0x2200 && f.requests[5].size == kDpReceiverCapBytes);
    CHECK(f.statusReads == 7 && f.trainingStatus.empty() && !f.ddcOpen);
    CHECK(f.dpcd[0x107] == 0x10 && f.dpcd[0x108] == 1 && f.dpcd[0x101] == 0x84);
    CHECK(f.states == (std::vector<uint32_t>{1, 1u << blocks}));
    CHECK(f.regs[kState] == 0 && f.dpcd[0x102] == 0 && (f.regs[kMain] & 1));
    const uint8_t patterns[] = {0x22, 0x23, 7};
    const std::vector<uint8_t> settings{1, 0x2a, 0x27};
    std::vector<uint8_t> driveWrites;
    unsigned statusReads = 0, chunks = 0, segments = 0;
    uint64_t patternAt = 0;
    for (const auto &req : f.requests) {
      if (req.i2c() && req.read) ++chunks;
      if (req.i2c() && req.address == 0x30) ++segments;
      if (!req.i2c() && req.address == 0x103 && !req.read) {
        CHECK(req.size == 4 && std::all_of(req.payload.begin(), req.payload.end(), [&](uint8_t value) {
          return value == req.payload[0];
        }));
        driveWrites.push_back(req.payload[0]);
      }
      if (!req.i2c() && req.address == 0x102 && !req.read && req.size == 5) {
        CHECK(req.payload[0] == (statusReads ? patterns[blocks - 1] : 0x21));
        CHECK(req.payload[1] == (statusReads ? 0x27 : 0));
        patternAt = req.started;
      }
      if (!req.i2c() && req.address == 0x202 && req.read) {
        if (statusReads == 0) CHECK(req.started - patternAt == 200); // 100 us AUX completion + 100 us CR
        if (statusReads == 4) CHECK(req.started - patternAt == 4100); // 100 us completion + 4 ms EQ
        ++statusReads;
      }
    }
    CHECK(driveWrites == settings && chunks == 8 * blocks && segments == (blocks >= 3 ? blocks - 2 : 0));
    const size_t stores = f.stores.size();
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Ignored && f.stores.size() == stores);
    const auto unplug = event(3, true, false);
    CHECK(engine.trainingEvent(1, unplug, {hpd, hpd.observe(unplug)}, result) == DpDiscoveryStatus::Disconnected);
    checkUsbRestored(f, combo);
  }
}

// Discovery promotes true native DisplayID 5K@60Hz DSC when 4-lane HBR2 cannot carry 5K uncompressed; preferring the
// uncompressed 4K60 mode or retraining switches FEC/DSC cleanly.
void testTrainingDsc()
{
  Fake f;
  prepareEdid(f, 1);
  const uint8_t uhd[] = {0x08, 0xe8, 0x00, 0x30, 0xf2, 0x70, 0x5a, 0x80, 176, 88, 0x8a, 0, 0, 0, 0, 0, 0, 0x1e};
  std::copy(std::begin(uhd), std::end(uhd), f.edid.begin() + 54);
  uint8_t *const did = f.edid.data() + 128;
  const uint8_t block[] = {0x70, 0x12, 23, 3, 0, 3, 1, 20, 0xdc, 0x79, 1, 0x84, 0xff, 19, 103, 1, 23, 128, 95, 0,
                           63, 11, 61, 0, 47, 0, 7, 0};
  std::copy(std::begin(block), std::end(block), did);
  unsigned sum = 0;
  for (unsigned i = 1; i < 28; ++i) sum += did[i];
  did[28] = uint8_t(0 - sum);
  sum = 0;
  for (unsigned i = 0; i < 127; ++i) sum += did[i];
  did[127] = uint8_t(0 - sum);
  f.edid[126] = 1;
  sealEdid(f.edid.data());
  f.dpcd[0x001] = 0x14; // HBR2 sink: 5K60 needs DSC over 4 lanes.
  f.dpcd[0x090] = 1;
  const uint8_t dscCaps[] = {1, 0x21, 0, 0, 0x0a, 0, 1, 0, 0, 1, 2, 1, 8};
  for (size_t i = 0; i < sizeof dscCaps; ++i) f.dpcd[0x060 + i] = dscCaps[i];
  f.dpcd[0x280] = 1;

  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingHpd hpd;
  const auto plug = event(3, true);
  const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
  DpDiscovery result;
  CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
  CHECK(result.modes.count == 2 && result.chosenMode == 0 && result.modes.nativeWidth == 5120 &&
        result.modes.nativeHeight == 2880);
  CHECK(result.modes.modes[0].dsc && result.modes.modes[0].horizontal.active == 5120 &&
        result.modes.modes[0].pixelHz == 967330000);
  CHECK(!result.modes.modes[1].dsc && result.modes.modes[1].pixelHz == 594000000);
  CHECK(result.dscConfig.slices == 4 && result.dscConfig.sliceHeight == 72);
  CHECK(result.training.link.rateKhz == kDpHbrKhz && result.training.link.lanes == 4 && f.dpcd[0x120] == 1);
  const DpExternalTiming compressed = result.modes.modes[0], uncompressed = result.modes.modes[1];
  CHECK(engine.sendVideo(true) && f.dpcd[0x160] == 1);
  // Back to the uncompressed mode on the standing link: the sink is told to stop correcting and decoding.
  DpLink link{};
  CHECK(engine.retrainFor(uncompressed, {}, link) && link.rateKhz == kDpHbr2Khz && link.lanes == 4);
  CHECK(f.dpcd[0x160] == 0 && f.dpcd[0x120] == 0);
  CHECK(engine.retrainFor(compressed, result.dscConfig, link) && link.rateKhz == kDpHbrKhz && link.lanes == 4);
  CHECK(f.dpcd[0x120] == 1 && engine.sendVideo(true) && f.dpcd[0x160] == 1);
  CHECK(engine.close());

  DpComboPhy combo2(f.ops());
  DpAuxEngine engine2(2, combo2);
  DpTrainingHpd hpd2;
  const auto plug2 = event(3, true);
  const DpTrainingTicket ticket2{hpd2, hpd2.observe(plug2)};
  DpDiscovery chosen;
  engine2.preferTiming(uncompressed);
  CHECK(engine2.trainingEvent(1, plug2, ticket2, chosen) == DpDiscoveryStatus::Trained);
  CHECK(chosen.chosenMode == 1 && !chosen.dscConfig.slices && !chosen.modes.modes[1].dsc);
  CHECK(chosen.training.link.rateKhz == kDpHbr2Khz && chosen.training.link.lanes == 4);
  CHECK(f.dpcd[0x120] == 0);
  CHECK(engine2.close());
  checkUsbRestored(f, combo2);
}

// DSC-only 4K/5K monitors on a 2-lane dock (0 uncompressed modes fit) and DSC->DSC HBR3->HBR2 link-training step-down.
void testDscOnlyAndChosenStepDown()
{
  // (1) DSC-only 4K + 120/160 Hz monitor on Pin D (2 lanes): 0 uncompressed modes fit; DpAuxEngine still probes DSC
  // and lights up 3840x2160@60 DSC while admitting 4K120 DSC on a 2-slice 600 MP/s sink.
  Fake f;
  prepareEdid(f, 1);
  const uint8_t uhdCta[] = {0x08, 0xe8, 0x00, 0x30, 0xf2, 0x70, 0x5a, 0x80, 176, 88, 0x8a, 0, 0, 0, 0, 0, 0, 0x1e};
  std::copy(std::begin(uhdCta), std::end(uhdCta), f.edid.begin() + 54);
  // DisplayID v1.3 Type VII (0x22, rev 1) with 4K160 (1,405,440 kHz) and 4K120 (1,096,800 kHz).
  uint8_t *const did = f.edid.data() + 128;
  std::fill_n(did, 128, 0);
  did[0] = 0x70;
  did[1] = 0x13;
  did[2] = 43;
  did[3] = 3;
  did[4] = 0;
  did[5] = 0x22;
  did[6] = 0x01;
  did[7] = 40;
  const auto putType7 = [&](size_t at, uint32_t pixelKhz, uint16_t vBlank) {
    const uint32_t clk = pixelKhz - 1;
    did[at + 0] = uint8_t(clk);
    did[at + 1] = uint8_t(clk >> 8);
    did[at + 2] = uint8_t(clk >> 16);
    did[at + 3] = 0;
    const uint8_t fields[] = {0xff, 14, 159, 0, 47, 0x80, 31, 0, 0x6f, 8, uint8_t(vBlank - 1), 0, 2, 0, 4, 0};
    std::copy(std::begin(fields), std::end(fields), did + at + 4);
  };
  putType7(8, 1405440, 36);
  putType7(28, 1096800, 125);
  unsigned sum = 0;
  for (unsigned i = 1; i < 48; ++i) sum += did[i];
  did[48] = uint8_t(0 - sum);
  sealEdid(did);
  f.edid[126] = 1;
  sealEdid(f.edid.data());

  f.dpcd[0x000] = 0x14;
  f.dpcd[0x001] = 0x1e;
  f.dpcd[0x090] = 1;
  const uint8_t dsc2Slice600[] = {1, 0x21, 0, 0, 0x02, 0, 1, 0, 0, 1, 2, 6, 0};
  for (size_t i = 0; i < sizeof dsc2Slice600; ++i) f.dpcd[0x060 + i] = dsc2Slice600[i];
  f.dpcd[0x280] = 1;

  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingHpd hpd;
  const auto plug = event(4, false); // Pin D: 2 lanes, 0 uncompressed modes fit (594 MHz > 540 MHz)
  const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
  DpDiscovery result;
  CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
  CHECK(result.modes.count == 2 && result.chosenMode == 0);
  CHECK(result.modes.modes[0].dsc && result.modes.modes[0].horizontal.active == 3840 &&
        result.modes.modes[0].pixelHz == 594000000);
  CHECK(result.modes.modes[1].dsc && result.modes.modes[1].horizontal.active == 3840 &&
        result.modes.modes[1].pixelHz == 1096800000);
  const DpExternalTiming mode4k120Dsc = result.modes.modes[1];
  CHECK(result.dscConfig.slices == 2 && result.training.link.rateKhz == kDpHbr2Khz && result.training.link.lanes == 2);
  CHECK(engine.sendVideo(true) && f.dpcd[0x160] == 1);
  CHECK(engine.close());
  checkUsbRestored(f, combo);

  // (2) Add 2560x1440@60 DTD[1], prefer 4K@120Hz DSC on Pin D (2-lane HBR3), and fail HBR3 CR/EQ so link training steps
  // down to 2-lane HBR2: DpAuxEngine preserves DSC and lands on 4K@60Hz DSC instead of dropping to 2560x1440@60!
  const uint8_t qhdRb[] = {0x56, 0x5e, 0x00, 0xa0, 0xa0, 0xa0, 0x29, 0x50, 0x30, 0x20, 0x35, 0x00, 0, 0, 0, 0, 0, 0x1a};
  std::copy(std::begin(qhdRb), std::end(qhdRb), f.edid.begin() + 72);
  sealEdid(f.edid.data());
  f.trainingStatus.assign(6, {0, 0, 0, 0, 1}); // HBR3 fails CR
  f.trainingStatus.push_back({0x11});          // HBR2 locks CR
  f.trainingStatus.push_back({0x77, 0, 1});    // HBR2 locks EQ

  DpComboPhy comboStep(f.ops());
  DpAuxEngine engineStep(2, comboStep);
  engineStep.preferTiming(mode4k120Dsc);
  DpTrainingHpd hpdStep;
  const auto plugStep = event(4, false);
  DpDiscovery stepResult;
  CHECK(engineStep.trainingEvent(1, plugStep, {hpdStep, hpdStep.observe(plugStep)}, stepResult) == DpDiscoveryStatus::Trained);
  CHECK(stepResult.training.link.rateKhz == kDpHbr2Khz && stepResult.training.link.lanes == 2);
  CHECK(stepResult.chosenMode == 0 && stepResult.modes.count == 2);
  CHECK(stepResult.modes.modes[0].dsc && stepResult.modes.modes[0].horizontal.active == 3840 &&
        stepResult.modes.modes[0].vertical.active == 2160 && stepResult.modes.modes[0].pixelHz == 594000000);
  CHECK(!stepResult.modes.modes[1].dsc && stepResult.modes.modes[1].horizontal.active == 2560);
  CHECK(stepResult.dscConfig.slices == 2 && f.dpcd[0x120] == 1);
  CHECK(engineStep.sendVideo(true) && f.dpcd[0x160] == 1);
  CHECK(engineStep.close());
  checkUsbRestored(f, comboStep);
}

// (c) HBR3 -> HBR2 step-down on a 2-lane dock enables DSC on a 4K DSC monitor and promotes 3840x2160@60 DSC to modes[0].
void testHbr3ToHbr2DscStepDown()
{
  Fake f;
  prepareEdid(f, 1);
  // Preferred DTD: 4K60 CVT-RB (533,250 kHz, fits 2-lane HBR3 uncompressed, needs DSC on 2-lane HBR2).
  // Second DTD: 2560x1440@60 CVT-RB (241,500 kHz, fits 2-lane HBR2 uncompressed).
  const uint8_t uhdRb[] = {0x4d, 0xd0, 0x00, 0xa0, 0xf0, 0x70, 0x3e, 0x80, 0x30, 0x20, 0x35, 0x00, 0, 0, 0, 0, 0, 0x1a};
  const uint8_t qhdRb[] = {0x56, 0x5e, 0x00, 0xa0, 0xa0, 0xa0, 0x29, 0x50, 0x30, 0x20, 0x35, 0x00, 0, 0, 0, 0, 0, 0x1a};
  std::copy(std::begin(uhdRb), std::end(uhdRb), f.edid.begin() + 54);
  std::copy(std::begin(qhdRb), std::end(qhdRb), f.edid.begin() + 72);
  sealEdid(f.edid.data());
  f.dpcd[0x000] = 0x14;
  f.dpcd[0x001] = 0x1e; // sink advertises HBR3
  f.dpcd[0x090] = 1;    // FEC capable
  const uint8_t dscCaps[] = {1, 0x21, 0, 0, 0x0a, 0, 1, 0, 0, 1, 2, 1, 8};
  for (size_t i = 0; i < sizeof dscCaps; ++i) f.dpcd[0x060 + i] = dscCaps[i];
  f.dpcd[0x280] = 1;
  // Simulate a 2-lane dock/cable where HBR3 fails CR/EQ, forcing step-down to HBR2.
  f.trainingStatus.assign(6, {0, 0, 0, 0, 1});
  f.trainingStatus.push_back({0x11});
  f.trainingStatus.push_back({0x77, 0, 1});
  // Second train (DSC 4K60) tries HBR2 2-lane first and locks immediately.
  f.trainingStatus.push_back({0x11});
  f.trainingStatus.push_back({0x77, 0, 1});

  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingHpd hpd;
  const auto plug = event(4, false); // Pin D: 2 DP lanes + USB 3.0
  const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
  DpDiscovery result;
  CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
  CHECK(result.training.link.rateKhz == kDpHbr2Khz && result.training.link.lanes == 2);
  CHECK(result.chosenMode == 0 && result.modes.preferred == 0 && result.modes.count == 2);
  CHECK(result.modes.modes[0].dsc && result.modes.modes[0].horizontal.active == 3840 &&
        result.modes.modes[0].vertical.active == 2160 && result.modes.modes[0].pixelHz == 533250000);
  CHECK(!result.modes.modes[1].dsc && result.modes.modes[1].horizontal.active == 2560 &&
        result.modes.modes[1].vertical.active == 1440);
  CHECK(result.dscConfig.slices != 0 && f.dpcd[0x120] == 1);
  CHECK(engine.sendVideo(true) && f.dpcd[0x160] == 1);
  CHECK(engine.close());
  checkUsbRestored(f, combo);
}

void testTrainingFailures()
{
  for (unsigned bad : {0u, 1u, 2u, 3u}) {
    Fake f;
    prepareEdid(f, 2);
    if (bad == 0) f.edid[127] ^= 1;
    if (bad == 1) f.edid[255] ^= 1;
    if (bad == 2) {
      f.edid[0] = 1;
      sealEdid(f.edid.data());
    }
    if (bad == 3) {
      f.edid[132] = 0x22; // Audio blocks contain whole three-byte descriptors.
      sealEdid(f.edid.data() + 128);
    }
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, false);
    DpDiscovery result;
    const auto status = engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result);
    if (bad == 1 || bad == 3) {
      CHECK(status == DpDiscoveryStatus::Trained && result.edid.modeCount == 1 && result.edid.extensionCount == 1);
      CHECK(result.edid.hasAudio() == (bad == 3)); // only the block with a bad checksum is left out
      CHECK(result.edidLength == 256 && std::equal(f.edid.begin(), f.edid.begin() + 256, result.edidRaw));
      CHECK(engine.close());
    } else {
      CHECK(status == DpDiscoveryStatus::EdidError && result.edidRead == DpEdidRead::InvalidEdid);
      CHECK(!result.edid.modeCount && f.links.empty() && f.statusReads == 0);
    }
    checkUsbRestored(f, combo);
  }
  for (const auto fault : {Fault::Nack, Fault::Defer, Fault::None}) {
    Fake f;
    prepareEdid(f, 1);
    f.statusFaults = fault == Fault::None ? std::deque{Fault::Defer, Fault::Defer, Fault::Defer}
                                        : std::deque{fault};
    if (fault == Fault::None) f.lasting = 1;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    const auto status = engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result);
    // Its late answer is waited for; no answer fails this rate, and the sink that still takes writes is trained at the next.
    CHECK(status == DpDiscoveryStatus::Trained && f.statusFaults.empty());
    CHECK(f.dpcd[0x102] == 0 && f.regs[kState] == 0);
    if (fault == Fault::None) {
      CHECK(result.training.attempts == 1 && f.statusReads == 5);
    } else {
      CHECK(result.training.attempts == 2 && f.statusReads == kAuxAttempts + 2);
    }
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
}

void testSinkCapsRetry()
{
  // The window's bound: the first read plus kSinkCapsRetries more, each kSinkCapsRetryUs after the last.
  const auto capsReads = [](const Fake &f) {
    return std::count_if(f.requests.begin(), f.requests.end(),
                         [](const Transfer &r) { return !r.i2c() && r.read && r.address == 0 && r.size == 16; });
  };
  {
    // One silent read (a hub re-attaching its upstream link), then the sink answers: trained, one wait.
    Fake f;
    prepareEdid(f, 1);
    f.capsFaults = {Fault::Nack};
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::Trained);
    CHECK(result.capsRetries == 1 && capsReads(f) == kAuxAttempts + 1 && f.capsDelays == 1 && f.capsFaults.empty());
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    // The AUX attempt bound of each read is unchanged: a timed-out read still spends all its attempts inside the window.
    Fake f;
    prepareEdid(f, 1);
    f.capsFaults = {Fault::Nack, Fault::Timeout, Fault::Nack};
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::Trained);
    CHECK(result.capsRetries == 3 && capsReads(f) == 3 * kAuxAttempts + 1 && f.capsDelays == 3 && f.capsFaults.empty() &&
          f.resets == kAuxAttempts);
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    // A sink that never answers: the window closes the route after exactly the bound, with the last wire status reported.
    Fake f;
    prepareEdid(f, 1);
    f.capsFaults.assign(kSinkCapsRetries + 1, Fault::Nack);
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    const auto status = engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result);
    CHECK(status == DpDiscoveryStatus::CapsError && result.training.status == DpTrainStatus::AuxError);
    CHECK(result.training.auxStatus == DpAuxStatus::Nack && result.capsRetries == kSinkCapsRetries);
    CHECK(capsReads(f) == (kSinkCapsRetries + 1) * kAuxAttempts && f.capsDelays == kSinkCapsRetries && f.capsFaults.empty());
    CHECK(f.us >= kSinkCapsRetryUs * kSinkCapsRetries && !engine.active() && !result.restorePending);
    checkUsbRestored(f, combo);
  }
  {
    // HPD lost inside the window: the route is closed at once, no further read.
    Fake f;
    prepareEdid(f, 1);
    f.capsFaults.assign(3, Fault::Nack);
    f.unplug = event(4, true, false);
    f.dropCapsAt = 2;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    f.trainingHpd = &hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::HpdLost);
    CHECK(result.capsRetries == 2 && result.training.auxStatus == DpAuxStatus::HpdLost);
    // The revocation is checked before the third read: nothing more reaches the wire (one scripted fault stays).
    CHECK(capsReads(f) == 2 * kAuxAttempts && f.capsDelays == 2 && f.capsFaults.size() == 1 && !engine.active());
    checkUsbRestored(f, combo);
  }
  {
    Fake f;
    prepareEdid(f, 1);
    f.dpcd[0] = 0;
    f.zeroCaps = true;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::Trained);
    CHECK(result.capsRetries == 1 && f.capsDelays == 1 && result.caps.revision == 0x14);
    CHECK(engine.close());
  }
  {
    // Caps the sink answered but that do not parse are not a wire failure: no retry, no wait.
    Fake f;
    prepareEdid(f, 1);
    f.dpcd[1] = 0;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::CapsError);
    CHECK(result.capsRetries == 0 && result.training.auxStatus == DpAuxStatus::Ack && capsReads(f) == 1 && f.capsDelays == 0);
    checkUsbRestored(f, combo);
  }
}

void testTrainingFallback()
{
  Fake f;
  prepareEdid(f, 1);
  // The first attempt raises swing before failing five polls at that level.
  f.trainingStatus.assign(6, {0, 0, 0, 0, 1});
  f.trainingStatus.resize(21); // Five more failed polls at each remaining four-lane rate (HBR, HBR2, HBR3).
  f.trainingStatus.push_back({0x11});
  f.trainingStatus.push_back({0x77, 0, 1});
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingHpd hpd;
  const auto plug = event(3, true);
  DpDiscovery result;
  CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::Trained);
  CHECK(result.training.attempts == 5 && result.training.link.lanes == 2 && result.training.link.rateKhz == 270000);
  CHECK(f.links == (std::vector<std::pair<uint32_t, unsigned>>{
    {162000000, 4}, {270000000, 4}, {540000000, 4}, {810000000, 4}, {270000000, 2},
  }));
  CHECK(f.statusReads == 23 && f.trainingStatus.empty() && f.dpcd[0x103] == 0);
  for (const auto &req : f.requests)
    if (!req.read && req.address == 0x102 && req.payload[0] == 0x21)
      CHECK(std::all_of(req.payload.begin() + 1, req.payload.end(), [](uint8_t drive) { return drive == 0; }));
  CHECK(engine.close());
  checkUsbRestored(f, combo);
}

void testTrainingHpdDrop()
{
  Fake f;
  prepareEdid(f, 1);
  f.requireAdjust = true;
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingHpd hpd;
  f.trainingHpd = &hpd;
  f.dropHpdAt = 2;
  f.unplug = event(3, true, false);
  const auto plug = event(3, true);
  const DpTrainingTicket old{hpd, hpd.observe(plug)};
  DpDiscovery result;
  CHECK(engine.trainingEvent(1, plug, old, result) == DpDiscoveryStatus::HpdLost);
  CHECK(result.training.auxStatus == DpAuxStatus::HpdLost && f.statusReads == 2 && f.resets == 0);
  CHECK(!old.current() && f.requestsAtDrop == f.requests.size() && !engine.sendVideo());
  CHECK(f.regs[kTrans] == 0 && f.regs[kState] == 0 && !(f.regs[kMain] & 1));
  for (uint64_t bank : {kTxA, kTxB}) {
    CHECK(f.regs[bank + 0x14] == 0 && f.regs[bank + 0x0c] == 0);
    for (size_t i = f.storesAtDrop; i < f.stores.size(); ++i)
      if (f.stores[i].first == bank + 0x14 || f.stores[i].first == bank + 0x0c) CHECK(!f.stores[i].second);
  }
  checkUsbRestored(f, combo);

  const DpTrainingTicket fresh{hpd, hpd.observe(plug)};
  const size_t stores = f.stores.size();
  CHECK(engine.trainingEvent(1, plug, old, result) == DpDiscoveryStatus::Ignored && f.stores.size() == stores);
  CHECK(engine.trainingEvent(1, plug, fresh, result) == DpDiscoveryStatus::Trained);
  CHECK(engine.close());
  checkUsbRestored(f, combo);
}

void testTrainingMailbox()
{
  Fake f;
  prepareEdid(f, 1);
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingEvents events;
  DpDiscovery result;
  PortEvent work;
  uint32_t generation = 0;
  const auto run = [&](uint64_t ms = 0) {
    CHECK(events.pending() && events.take(work, generation) && !events.pending());
    return engine.trainingEvent(1, work, events.ticket(generation), result, ms);
  };

  const auto four = event(3, false);
  const auto two = event(4, true);
  events.submit(four);
  CHECK(run() == DpDiscoveryStatus::Trained && result.training.link.lanes == 4);
  const auto stale = events.ticket(generation);
  CHECK(engine.sendVideo());
  events.submit(event(3, false, false));
  events.submit(two);
  auto other = event(3, false);
  other.port = 1;
  for (unsigned i = 0; i < 32; ++i) events.submit(other);
  CHECK(!stale.current());
  CHECK(run() == DpDiscoveryStatus::Trained && result.training.link.lanes == 2);
  CHECK(f.claimCount == 2 && f.unclaimCount == 1 && f.regs[kPhy + 0x1c] == 0x4c);
  CHECK(std::count(f.states.begin(), f.states.end(), 0x100) == 1); // Park before changing the route.
  CHECK(engine.trainingEvent(1, four, stale, result) == DpDiscoveryStatus::Ignored && f.unclaimCount == 1);

  auto irq = two;
  irq.irq = true;
  events.submit(irq);
  events.submit(two); // Duplicate HPD-high preserves the pending IRQ.
  f.dpcd[0x202] = 0x77;
  f.dpcd[0x204] = 1;
  const size_t requests = f.requests.size();
  CHECK(engine.sendVideo());
  CHECK(run() == DpDiscoveryStatus::Ignored && work.irq);
  CHECK(f.requests.size() == requests + 1 && f.requests.back().address == 0x200 &&
        f.requests.back().size == 8 && f.regs[kState] == 0x80 && f.claimCount == 2);

  f.dpcd[0x204] = 0; // Loss of alignment, with HPD still high.
  events.submit(irq);
  CHECK(run() == DpDiscoveryStatus::Ignored && engine.irqRetryPending());
  events.submit(irq);
  CHECK(run(100) == DpDiscoveryStatus::Ignored && engine.irqRetryPending());
  events.submit(irq);
  CHECK(run(200) == DpDiscoveryStatus::Trained && f.claimCount == 3 && f.unclaimCount == 2);
  auto unplug = event(4, true, false);
  unplug.irq = true;
  events.submit(unplug);
  f.failRelease = true;
  CHECK(run() == DpDiscoveryStatus::RouteError && !work.irq);
  CHECK(result.restorePending && engine.restorePending() && !engine.sendVideo() && f.claimed);
  f.failRelease = false;
  CHECK(engine.close() && !engine.restorePending());
  checkUsbRestored(f, combo);
}

void testTrainingPllDrop()
{
  Fake f;
  prepareEdid(f, 1);
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingHpd hpd;
  f.trainingHpd = &hpd;
  f.dropDuringPllWait = true;
  f.unplug = event(4, true, false);
  const auto plug = event(4, true);
  DpDiscovery result;
  CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::HpdLost);
  CHECK(result.training.status == DpTrainStatus::AuxError && result.training.auxStatus == DpAuxStatus::HpdLost);
  CHECK(!f.dropDuringPllWait && f.links.empty() && f.statusReads == 0);
  CHECK(f.regs[kPhy + 0x10] == 0x09); // Wait cancelled before the next PHY configuration step.
  checkUsbRestored(f, combo);
}

void testDockPrefix()
{
  Fake f;
  prepareEdid(f, 4);
  f.edid[126] = 255;
  sealEdid(f.edid.data());
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  CHECK(engine.hpd(event(3, true)));
  std::array<uint8_t, 512> raw{};
  size_t length;
  EdidInfo info;
  CHECK(engine.readEdid(raw.data(), raw.size(), length) == DpEdidRead::Ok && length == 512);
  CHECK(parseEdidPrefix(raw.data(), length, info) == EdidStatus::Ok && info.extensionCount == 3);
  CHECK(raw == f.edid && edid_detail::edidChecksumOk(raw.data()));
  f.edid[256] = 0x70; // bad DisplayID inner checksum after good CTA
  sealEdid(f.edid.data() + 256);
  CHECK(engine.readEdid(raw.data(), raw.size(), length) == DpEdidRead::Ok && length == 512);
  CHECK(parseEdidPrefix(raw.data(), length, info) == EdidStatus::Ok && info.extensionCount == 3);
  CHECK(raw == f.edid && info.hasAudio());
  // Nothing but short reads after an ACKed first chunk in segment 1. Each attempt
  // must send the segment and offset again and terminate the open transaction.
  f.faults.assign(18, Fault::None);
  for (unsigned i = 0; i < kAuxAttempts; ++i)
    f.faults.insert(f.faults.end(), {Fault::None, Fault::None, Fault::None, Fault::Short, Fault::None});
  const size_t first = f.requests.size();
  CHECK(engine.readEdid(raw.data(), raw.size(), length) == DpEdidRead::Ok && length == 272);
  CHECK(f.requests.size() == first + 18 + 5 * kAuxAttempts && f.faults.empty() && !f.ddcOpen);
  CHECK(parseEdidPrefix(raw.data(), length, info) == EdidStatus::Ok && info.extensionCount == 1);
  CHECK(engine.close());
}

void testDockCancellation()
{
  for (unsigned cause : {1u, 2u, 3u}) {
    Fake f;
    prepareEdid(f, 2);
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    DpDiscovery result;
    auto plug = event(3, true);
    const DpTrainingTicket ticket{hpd, hpd.observe(plug), piano_port_stale};
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
    CHECK(engine.sendVideo());
    plug.irq = true;
    f.dpcd[0x204] = 0;
    CHECK(engine.trainingEvent(1, plug, ticket, result, 1) == DpDiscoveryStatus::Ignored);
    CHECK(engine.irqRetryPending());
    if (cause == 3) {
      f.dpcd[0x204] = 1;
      CHECK(engine.trainingEvent(1, plug, ticket, result, 101) == DpDiscoveryStatus::Ignored);
      CHECK(!engine.irqRetryPending() && f.claimCount == 1 && f.regs[kState] == 0x80);
      f.dpcd[0x204] = 0x41;
      f.edid[255] ^= 1; // temporarily unverifiable extension with identical base
      for (unsigned ms = 200; ms <= 1700; ms += 100) {
        CHECK(engine.trainingEvent(1, plug, ticket, result, ms) == DpDiscoveryStatus::Ignored);
        CHECK(engine.trained() && f.claimCount == 1 && engine.irqRetryPending() == (ms < 1700));
        f.dpcd[0x204] = 1;
      }
    } else {
      const auto requests = f.requests.size();
      hpd.observe(event(3, cause == 1, cause == 2));
      CHECK(!engine.irqRetryPending());
      CHECK(engine.trainingEvent(1, plug, ticket, result, 101) == DpDiscoveryStatus::Ignored);
      CHECK(f.requests.size() == requests);
    }
    CHECK(engine.close() && !engine.irqRetryPending());
    checkUsbRestored(f, combo);
  }
}

void testTrainingBranch()
{
  Fake f;
  prepareEdid(f, 1);
  f.dpcd[5] = 1; // A downstream port is present.
  f.dpcd[7] = 2;
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingHpd hpd;
  DpDiscovery result;
  auto plug = event(3, true);
  const auto ticket = DpTrainingTicket{hpd, hpd.observe(plug)};
  CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::TopologyError);
  CHECK(f.requests.back().address == 0x200 && f.requests.back().size == 1 &&
        std::count_if(f.requests.begin(), f.requests.end(), [](const Transfer &r) { return !r.i2c() && r.read && r.address == 0 && r.size == 16; }) == 1);
  checkUsbRestored(f, combo);

  plug.irq = true;
  f.dpcd[0x200] = 0x81;
  CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
  f.dpcd[0x200] = 2;
  f.dpcd[0x202] = 0x77;
  f.dpcd[0x203] = 0x77;
  f.dpcd[0x204] = 1;
  CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Ignored);
  f.dpcd[0x200] = 0;
  for (unsigned ms = 0; ms < 1500; ms += 100) {
    CHECK(engine.trainingEvent(1, plug, ticket, result, ms) == DpDiscoveryStatus::Ignored);
    CHECK(engine.irqRetryPending() && engine.trained());
    const size_t reads = f.requests.size();
    CHECK(engine.trainingEvent(1, plug, ticket, result, ms + 99) == DpDiscoveryStatus::Ignored);
    CHECK(f.requests.size() == reads);
  }
  CHECK(engine.trainingEvent(1, plug, ticket, result, 1500) == DpDiscoveryStatus::TopologyError);
  checkUsbRestored(f, combo);
}

void testTrainingGate()
{
  for (const auto &args : {std::pair{0u, 1u}, {1u, 1u}, {2u, 0u}, {3u, 2u}}) {
    Fake f;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(args.first, combo);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    const auto unplug = event(3, false, false);
    DpDiscovery result;
    CHECK(engine.trainingEvent(args.second, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::Ignored);
    CHECK(engine.trainingEvent(args.second, unplug, {hpd, hpd.observe(unplug)}, result) == DpDiscoveryStatus::Ignored);
    CHECK(!f.claimAttempts && f.stores.empty() && !f.reads && f.gets.empty());
  }
}

// The port as its owner has it: the firmware's notification, PianoUsbHost's pins and switch order, then the display's pass.
struct Port {
  pianousbhost::PortPins pins;
  DpConnector connector;

  void notify(const uint8_t *frame)
  {
    pianousbhost::PortNotification n;
    CHECK(pianousbhost::decodePort(frame, 32, n));
    if (pins.take(n)) portStale = true;
  }
  void notify(unsigned pin, bool flip, bool hpd = true, bool irq = false)
  {
    uint8_t frame[32] = {0x0c, 0x80, 0, 0, 2, 0, 0, 0, 0x16, 0, 1, 0xff};
    frame[13] = flip;
    frame[14] = pin == 3 || pin == 5 ? 2 : 3;
    frame[20] = uint8_t(pin | (hpd ? 0x40 : 0) | (irq ? 0x80 : 0));
    notify(frame);
  }
  bool pass(PortEvent &work, DpTrainingTicket &ticket, bool awake = true)
  {
    portStale = false;
    connector.pass(pins.display(awake));
    return connector.take(work, ticket);
  }
};
Port *livePort;

void testPortPasses()
{
  for (bool duringPll : {false, true}) {
    for (bool gone : {false, true}) {
      Port port;
      livePort = &port;
      Fake f;
      prepareEdid(f, 1);
      f.requireAdjust = true;
      PortEvent work;
      DpTrainingTicket ticket;
      CHECK(port.pass(work, ticket) && !activeDpRoute(work));
      port.notify(3, true);
      CHECK(port.pass(work, ticket) && ticket.current() && activeDpRoute(work) == activeDpRoute(event(3, true)));
      // A change in the middle of the training ends it at once: another pass is coming.
      static bool unplugged;
      unplugged = gone;
      f.replug = [](Fake &fixture) {
        livePort->notify(3, true, false);
        if (!unplugged) livePort->notify(3, true);
        fixture.requestsAtDrop = fixture.requests.size();
      };
      if (duringPll) f.dropDuringPllWait = true;
      else f.dropHpdAt = 2;
      DpComboPhy combo(f.ops());
      DpAuxEngine engine(2, combo);
      DpDiscovery result;
      const auto old = ticket;
      CHECK(engine.trainingEvent(1, work, old, result) == DpDiscoveryStatus::HpdLost);
      CHECK(!old.current() && f.requestsAtDrop == f.requests.size() && !engine.sendVideo());
      checkUsbRestored(f, combo);
      CHECK(port.pass(work, ticket) && !old.current());
      if (gone) {
        CHECK(!activeDpRoute(work) && engine.trainingEvent(1, work, ticket, result) == DpDiscoveryStatus::Ignored);
        continue;
      }
      // Unplugged and plugged between two passes: another display on the same pins.
      CHECK(ticket.generation != old.generation && engine.trainingEvent(1, work, ticket, result) == DpDiscoveryStatus::Trained);
      CHECK(engine.sendVideo());
      // The same port again: nothing to do. An interrupt: one look at the sink.
      const auto stream = ticket.route();
      CHECK(port.pass(work, ticket) && ticket.generation == stream.generation);
      auto requests = f.requests.size();
      CHECK(engine.trainingEvent(1, work, ticket, result) == DpDiscoveryStatus::Ignored && f.requests.size() == requests);
      port.notify(3, true, true, true);
      CHECK(!portStale && port.pass(work, ticket) && work.irq);
      CHECK(engine.trainingEvent(1, work, ticket, result) == DpDiscoveryStatus::Ignored && f.requests.size() > requests);
      // A change that is not the display's leaves the stream alone until the next pass decides; a pass's own ticket is over.
      portStale = true;
      CHECK(stream.current() && !ticket.current() && engine.trained());
      uint8_t byte = 0x55;
      CHECK(engine.auxRead(0, &byte, 1) == DpAuxStatus::Ack);
      // The system sleeps: the link goes down in that pass, and comes back in the first one after it, on the same plug.
      CHECK(port.pass(work, ticket, false) && !activeDpRoute(work) && !stream.current());
      CHECK(engine.trainingEvent(1, work, ticket, result) == DpDiscoveryStatus::Disconnected);
      checkUsbRestored(f, combo);
      CHECK(port.pass(work, ticket) && engine.trainingEvent(1, work, ticket, result) == DpDiscoveryStatus::Trained);
      requests = f.requests.size();
      port.notify(4, true);   // the dock moved it to two lanes
      CHECK(port.pass(work, ticket) && work.pin == 4 && ticket.generation != stream.generation);
      CHECK(!engine.sendVideo() && engine.auxRead(0, &byte, 1) == DpAuxStatus::HpdLost && f.requests.size() == requests);
      CHECK(engine.trainingEvent(1, work, ticket, result) == DpDiscoveryStatus::Trained && result.training.link.lanes == 2);
      CHECK(engine.close());
      checkUsbRestored(f, combo);
    }
  }
  portStale = false;
}

// The real dock session of 2026-12-13 (include/tests/PianoUsbcDockCapture.h) through the port owner's decoder and pins: pin D beside
// USB 3, plug normal.
void testDockCapture()
{
  using namespace pianodock20261213;
  Port port;
  PortEvent work;
  DpTrainingTicket ticket;
  // Alt mode entered, HPD low: two lanes are the display's, nobody is on them.
  port.notify(kPanAttach);
  CHECK(port.pins.display(true).lanes == 2 && port.pass(work, ticket) && !activeDpRoute(work));
  // The plan PianoDp logs for it.
  PortState state;
  portStep(state, decodePortEvent(kPanAttach, sizeof kPanAttach));
  const PlugPlan plan = plugPlan(state);
  CHECK(plan.drive && plan.dioEnable == 0xf8 && plan.dioSelect == 0x18 && plan.qmpMode == 3 && plan.lanes == 2 && plan.usb3);
  const PortEvent high = decodePortEvent(kPanHpdHigh, sizeof kPanHpdHigh);
  CHECK(high.pin == 4 && high.orientation == 0 && activeDpRoute(high));
  port.notify(kPanHpdHigh);
  CHECK(portStale && port.pass(work, ticket) && ticket.current() && activeDpRoute(work) == activeDpRoute(high));
  port.notify(kPanDetach);
  CHECK(!ticket.current() && port.pass(work, ticket) && !activeDpRoute(work));
}

// The DPU's session over the port's real link. order: A the shared clock and bandwidth, C the pixel clock, V the controller sends,
// S the timing engine starts, I the link idles, E the engine ends, U the pixel clock off, R the shared clock released, L the link gone.
struct StreamFixture {
  using Result = pianodpd::Result;
  struct Output {
    StreamFixture &f;
    bool ready() { return f.ready; }
    bool acquire(const pianodpu::external::Timing &t)
    {
      CHECK(!f.shared && t.width);
      f.order += 'A';
      return f.shared = true;
    }
    bool start(uint64_t generation, const pianodpu::external::Timing &)
    {
      CHECK(f.session.current(generation) && f.pixelClock && f.order.back() == 'V');
      f.order += 'S';
      return f.running = true;
    }
    void stop()
    {
      CHECK(f.pixelClock);   // the timing engine ends at a frame's end: it still needs its clock
      f.order += 'E';
      f.running = false;
    }
    uint32_t frames() { return f.frame; }
    bool release()
    {
      CHECK(!f.pixelClock && !f.running);
      if (f.holdClocks) { ++f.held; return false; }
      f.order += 'R';
      f.shared = false;
      return true;
    }
  };

  DpAuxEngine &aux;
  StreamSession session;
  Output output{*this};
  pianodpu::dp::Session<Output> scanout{output};
  std::string order;
  uint32_t frame = 0;
  unsigned held = 0;
  bool ready = true, shared = false, pixelClock = false, running = false, holdClocks = false;

  explicit StreamFixture(DpAuxEngine &engine) : aux(engine)
  {
    aux.beforeClose([](void *p) {
      auto &f = *static_cast<StreamFixture *>(p);
      const auto old = f.session.generation();
      if (!old) return true;
      f.session.revoke();
      if (f.scanout.disconnect(old) != Result::ok) return false;
      f.session.drained();
      f.order += 'L';   // the link may now be stopped
      return true;
    }, this);
  }

  pianodpu::dp::Source source()
  {
    static constexpr auto get = [](void *p) -> StreamFixture & { return *static_cast<StreamFixture *>(p); };
    return {
      this,
      [](void *p, uint64_t generation) { return get(p).session.current(generation); },
      [](void *p) { get(p).order += 'C'; return get(p).pixelClock = true; },
      [](void *p) { get(p).order += 'V'; return get(p).aux.sendVideo(); },
      [](void *p) { get(p).order += 'I'; return get(p).aux.quiesceVideo(); },
      [](void *p) { get(p).order += 'U'; get(p).pixelClock = false; return true; },
    };
  }
};

void testStreamLifecycle()
{
  using namespace pianodpd;
  using namespace pianodpu::dp;
  std::map<std::string_view, uint32_t> args{{"piano-dp", 2}, {"piano-dp-train", 1}, {"piano-dp-live", 1},
    {"piano-dpu", 2}, {"piano-dpu-dp", 1}, {"piano-dpu-smmu", 3}, {"piano-dpu-flip", 4}};
  // G4 (2026-12-02): the governed panel/modes/flip terms are absent here, so they read the installed defaults (1/120/1):
  // the DP stream structure now coexists with the live 120 Hz panel and the panel flip path.
  const auto boot = [&](const char *key, uint32_t fallback) { return args.contains(key) ? args.at(key) : fallback; };
  CHECK(!streamRequested(0) && !streamRequested(1) && streamRequested(2) && !streamRequested(3));
  CHECK(streamProfile(boot) == Stream::desktop);
  args[kStreamArg] = 1;
  CHECK(streamProfile(boot) == Stream::off);
  args[kStreamArg] = 2;
  CHECK(streamProfile(boot) == Stream::desktop);
  for (auto key : {kStreamArg, kBootArg, "piano-dpu-flip", "piano-dpu-smmu"}) {
    const auto previous = args.at(key);
    args[key] = 0;
    CHECK(streamProfile(boot) == Stream::off);
    args[key] = previous;
  }
  // The panel coexistence terms keep the stream on at their governed defaults and any explicit panel-on value.
  for (auto [key, value] : {std::pair<const char *, uint32_t>{"piano-dpu-panel", 1}, {"piano-dpu-modes", 120}}) {
    args[key] = value;
    CHECK(streamProfile(boot) == Stream::desktop);
    args.erase(key);
  }
  for (auto key : {"piano-dp-fake", "piano-dp-fake-boot", "piano-dpu-refresh"}) {
    args[key] = 1;
    CHECK(streamProfile(boot) == Stream::off);
    args[key] = 0;
  }
  args["piano-dpu-dyn-refresh"] = 1;
  args["piano-dpu-direct-scanout"] = 1;
  CHECK(streamProfile(boot) == Stream::desktop);
  args["native-gop-display-builtin"] = 0;
  CHECK(streamProfile(boot) == Stream::off);
  args.erase("native-gop-display-builtin");
  args.erase("piano-dpu-dyn-refresh");
  // C0: the daily-line USB/host/sleep words no longer switch the stream structure off (run-time admissions instead).
  for (auto [key, value] : {std::pair<const char *, uint32_t>{"piano-sleep", 1}, {"piano-usb", 2}, {"piano-usbhost", 6},
                            {"piano-usbhost-handoff", 6}, {"piano-usbhost-uor", 1}}) {
    args[key] = value;
    CHECK(streamProfile(boot) == Stream::desktop);
    args.erase(key);
  }

  for (bool wide : {false, true}) {
    const bool flip = wide;
    Port port;
    livePort = &port;
    Fake link;
    prepareEdid(link, 1);
    if (wide) {
      // 3840x2160 at 60 Hz, 594 MHz, separate positive sync.
      constexpr uint8_t dtd[] = {0x08, 0xe8, 0x00, 0x30, 0xf2, 0x70, 0x5a, 0x80, 0xb0, 0x58, 0x8a, 0, 0, 0, 0, 0, 0, 0x1e};
      std::copy(std::begin(dtd), std::end(dtd), link.edid.begin() + 54);
    }
    link.edid[10] = 0x34;
    link.edid[11] = 0x12;
    link.edid[12] = 0x78;
    link.edid[13] = 0x56;
    link.edid[16] = 19;
    link.edid[17] = 32;
    link.edid[21] = 60;
    link.edid[22] = 34;
    const uint8_t name[] = {0, 0, 0, 0xfc, 0, 'D', 'P', ' ', 'S', 'i', 'n', 'k', 10};
    std::copy(std::begin(name), std::end(name), link.edid.begin() + 72);
    sealEdid(link.edid.data());
    auto combo = DpComboPhy(link.ops());
    DpAuxEngine aux(2, combo);
    StreamFixture f(aux);
    gopdp::HeadState display;
    uint64_t previous = 0;
    for (unsigned cycle = 0; cycle < 16; ++cycle) {
      PortEvent work;
      DpTrainingTicket ticket;
      DpDiscovery result;
      port.notify(3, flip);
      CHECK(port.pass(work, ticket));
      CHECK(aux.trainingEvent(1, work, ticket, result) == DpDiscoveryStatus::Trained);
      const auto modes = buildDpExternalModes(result.edid, result.training.link, DpPixelFormat::Rgb8);
      CHECK(modes.count == 1);
      const auto &mode = modes.modes[0];
      if (wide) CHECK(mode.horizontal.active == 3840 && mode.vertical.active == 2160 && mode.refresh16_16 == (60u << 16));
      else CHECK(mode == kTest1080p60);
      const auto sink = displaySink(result.edid);
      CHECK(sink.manufacturer == 0x5274 && sink.product == 0x1234 && sink.serial == 0x5678 &&
            sink.week == 19 && sink.year == 2022 && sink.widthMm == 600 && sink.heightMm == 340);
      CHECK(std::string_view(sink.name.text) == "DP Sink");
      f.session.begin(ticket.route());
      const auto generation = f.session.generation();
      CHECK(generation > previous);
      f.order.clear();
      const pianodpu::dp::Connection connection{sink, mode, result.training.link};
      CHECK(f.scanout.connect(generation, connection, f.source()) == Result::ok && f.order == "ACVS");
      // The first time a plug. A link that came back to the same display is the same display, showing again.
      const auto change = display.observe(f.scanout.head());
      const bool back = cycle % 2;   // it stayed announced over the end of every other cycle
      CHECK(back ? change.resumed && !change.plug && !change.unplug : change.plug && !change.resumed);
      CHECK(display.lit() && f.scanout.head().sink == sink && f.scanout.head().mode == mode && !f.scanout.head().dark);
      for (unsigned i = 0; i < 6; ++i) {
        ++f.frame;
        CHECK(display.observe(f.scanout.head()).vblank && !display.observe(f.scanout.head()).vblank);
      }
      port.notify(3, flip, false);
      port.pass(work, ticket);
      CHECK(f.scanout.head().dark && f.scanout.head().generation == generation);
      const auto ended = display.observe(f.scanout.head());
      CHECK(!ended.unplug && !ended.vblank && !display.lit());
      // The shared clock does not go down: the link waits for it, and nobody else gets the output.
      f.holdClocks = true;
      link.holdMainlink = !cycle;   // the controller does not let go: the DPU's side comes down, the link's restore waits
      CHECK(!aux.close() && aux.restorePending() && f.shared && link.claimed && f.order == "ACVSIEU");
      CHECK(f.scanout.connect(generation + 1, connection, f.source()) == Result::busy);
      f.holdClocks = false;
      if (!cycle) {
        CHECK(!aux.close() && !f.shared && link.claimed && f.order == "ACVSIEURL");
        link.holdMainlink = false;
      }
      CHECK(aux.close() && !f.shared && !f.pixelClock && !f.running && !f.scanout.owned() && f.order == "ACVSIEURL");
      CHECK(f.scanout.head().dark);
      if (back) {
        f.scanout.withdraw();
        CHECK(!f.scanout.head().generation && display.observe(f.scanout.head()).unplug);
      }
      checkUsbRestored(link, combo);
      previous = generation;
    }
    CHECK(f.held == 16);
  }
}

using pianopower::test::Bench;
using pianopower::test::Charger;

void setCable(Bench &charge, bool attached, const Charger &charger = {}, bool hub = false)
{
  charge.ch = charger;
  charge.hub = hub;
  charge.provider = charge.port.sinkSeen = false;
  charge.port.attached = charge.port.sourceSeen = charge.connected = attached;
  charge.bus = attached ? 5000 : 0;
  charge.rdo = attached ? pianopower::test::fixedRdo(1, 3000) : 0;
  charge.tick();
}

pianopower::test::Options stockBuck(unsigned hv = 1)
{
  return {.hv = hv, .order = true, .caps = true, .fvHot = true,
          .installed = true, .canon = true, .stockTable = true};
}

void chargerSwaps()
{
  using namespace pianopower::test;
  auto wall = fixedOnly();
  wall.fw[1][2] = wall.fixed9RdoMa = 3000;
  Bench charge(qc(PIANO_CHG_T_CDP), stockBuck());
  charge.link.cfg.source_max = 1;
  charge.m.source_aicl = piano_charge_source_aicl(&charge.link.cfg) != 0;
  charge.port.rpBits = 0;
  CHECK(!piano_charge_config_limit(&charge.link.cfg, 1, 80, 75));
  charge.ticks(5);
  CHECK(charge.bus == 5000 && charge.link.st.attached && !charge.raises);
  setCable(charge, false);
  CHECK(!charge.link.st.attached && !charge.contract.valid);
  charge.port.rpBits = 2;
  charge.hwAicl = 0;
  setCable(charge, true, wall);
  CHECK(charge.untilOn() && charge.bus == 9000 && charge.contract.mv == 9000);
  // the 9 V row at once: the policy no longer waits for the AICL enable to read back (8dec3d7680)
  // what the charger lists, 3 A, and the stock row's battery current for it, min(2 * ICL, 4000) (W-492)
  CHECK(charge.wrote(PIANO_CHG_FCC, 4000) && charge.wrote(PIANO_CHG_AICL_ENABLE, 1) && charge.icl == 3000);
  charge.hwAicl = 1;
  charge.ticks(4);
  CHECK(charge.icl == 3000 && charge.fcc == 4000);
  for (auto &gauge : charge.packs) gauge.tempDeciC = 460;
  charge.ticks(6);
  CHECK(charge.bus == 9000 && charge.icl == 3000 && charge.enable == 1);   // 46 C: no band of ours (W-485)
  for (auto &gauge : charge.packs) gauge.tempDeciC = 560;
  charge.ticks(6);
  CHECK(charge.bus == 5000 && charge.enable == 0);   // the hot stop at 55 C withdraws 9 V
  for (auto &gauge : charge.packs) gauge.tempDeciC = 300;
  CHECK(charge.untilOn(30));
  for (auto &gauge : charge.packs) gauge.socPct = 80;
  charge.ticks(5);
  CHECK(charge.bus == 9000 && charge.enable == 0 && charge.link.st.hold);
  for (auto &gauge : charge.packs) gauge.socPct = 75;
  charge.ticks(4);
  CHECK(!charge.link.st.hold && charge.bus == 9000 && charge.enable == 1);
  setCable(charge, false);
  CHECK(!charge.contract.valid && !charge.link.st.attached);
  CHECK(!piano_charge_config_transaction(&charge.link.cfg, 1, 80, 75, 2, 0));
  charge.link.syncPpsOption(charge.m);
  const size_t ppsStart = charge.writes.size();
  setCable(charge, true, ppsBank());
  CHECK(charge.untilOn() && charge.contract.protocol == PIANO_CONTRACT_PPS && charge.bus == 9000);
  CHECK(charge.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 3000), ppsStart));   // the whole current it lists, up to 3 A (W-492)
  setCable(charge, false);
  const unsigned raises = charge.raises;
  setCable(charge, true, qc(PIANO_CHG_T_SDP));
  charge.ticks(5);
  CHECK(charge.bus == 5000 && charge.raises == raises && !charge.link.st.volt_want_prop);
}

// The port's two users on one connector: the real PHY arbitration, the display's engine and scanout, and the charger beside them.
struct PortBench {
  boardmodel::Board usbBoard;
  boardmodel::Hal usbHal{usbBoard};
  pianousbhost::ComboPhy<boardmodel::Hal> phy{usbHal};
  Port port;
  Fake wire;
  DpComboPhy combo{wire.ops()};
  DpAuxEngine aux{2, combo};
  StreamFixture display;
  Bench charging;
  const bool flip;
  DpDiscovery discovery;
  DpTrainingTicket ticket;
  DpExternalTiming timing{};

  explicit PortBench(bool reversed)
      : display(aux), charging(pianopower::test::fixedOnly(), stockBuck()), flip(reversed)
  {
    wire.owner = &phy;
    prepareEdid(wire, 2);
    // A CTA-only monitor with a vendor-specific/empty manufacturer word.
    // 97 = UHD60, 95 = UHD30, 16 = FHD60.
    std::fill_n(wire.edid.begin() + 54, 18, 0);
    wire.edid[8] = wire.edid[9] = 0;
    const uint8_t cta[] = {2, 3, 8, 0, 0x43, 97, 95, 16};
    std::copy(std::begin(cta), std::end(cta), wire.edid.begin() + 128);
    sealEdid(wire.edid.data());
    sealEdid(wire.edid.data() + 128);
  }

  PianoUsbcObservation sample() { return piano_usbc_observe(&charging.contract, true, true, charging.now); }

  // The port owner's: USB 3 on the lanes the plug leaves it.
  bool usb3(bool on)
  {
    if (on) return phy.on(pianousbhost::kPhyUsb3, false, flip) && usbBoard.usb3Up();
    phy.off(pianousbhost::kPhyUsb3);
    return !usbBoard.usb3Up();
  }

  DpDiscoveryStatus pass(bool awake = true)
  {
    PortEvent event;
    CHECK(port.pass(event, ticket, awake));
    return aux.trainingEvent(1, event, ticket, discovery, charging.now);
  }
  DpDiscoveryStatus pan(unsigned pin, bool hpd = true, bool irq = false)
  {
    port.notify(pin, flip, hpd, irq);
    return pass();
  }

  pianodpd::Result connectAttempt(uint32_t expectedHz, bool providerReady = true)
  {
    using pianodpd::Result;
    const auto &link = discovery.training.link;
    const auto modes = buildDpExternalModes(discovery.edid, link, DpPixelFormat::Rgb8);
    CHECK(modes.count && modes.modes[0].pixelHz == expectedHz);
    timing = modes.modes[0];
    if (!providerReady) return Result::busy;
    display.session.begin(ticket.route());
    const auto gen = display.session.generation();
    const auto result = display.scanout.connect(gen, {displaySink(discovery.edid), timing, link}, display.source());
    if (result == Result::ok) CHECK(display.scanout.head().generation == gen);
    else if (!display.scanout.owned()) {
      display.session.revoke();
      display.session.drained();
    }
    return result;
  }

  void connect(uint32_t expectedHz) { CHECK(connectAttempt(expectedHz) == pianodpd::Result::ok); }

  void retired()
  {
    CHECK(!aux.active() && !display.scanout.owned() && !display.session.generation());
    checkUsbRestored(wire, combo);
  }
  void retire()
  {
    CHECK(aux.close());
    retired();
  }
};

void directDp(unsigned pin, bool flip)
{
  PortBench port(flip);
  CHECK(port.pan(pin) == DpDiscoveryStatus::Trained && port.discovery.training.link.lanes == 4);
  CHECK(port.discovery.caps.maxRateKhz == kDpHbr3Khz && port.discovery.training.link.rateKhz == kDpHbr2Khz);
  CHECK(!port.usb3(true));   // the display has all lanes; high speed needs none of them
  port.connect(594000000);
  port.wire.dpcd[0x202] = port.wire.dpcd[0x203] = port.wire.dpcd[0x204] = 0;
  port.wire.trainingStatus.assign(10, {}); // Fail HBR2 and HBR3 clock recovery, then accept HBR at four lanes.
  port.wire.holdIdle = true;
  CHECK(port.pan(pin, true, true) == DpDiscoveryStatus::Ignored && port.display.scanout.owned());
  port.charging.now += 200;
  CHECK(port.pan(pin, true, true) == DpDiscoveryStatus::Trained && port.discovery.training.link.rateKhz == kDpHbrKhz);
  CHECK(port.discovery.training.attempts == 3 && !port.display.scanout.owned());
  port.connect(148500000);
  CHECK(port.pan(pin, false) == DpDiscoveryStatus::Disconnected);
  port.retired();

  for (auto fault : {Fault::Nack, Fault::NoIrq}) {
    port.wire.statusFaults.assign(12, fault);   // at every rate and lane count
    CHECK(port.pan(pin) == DpDiscoveryStatus::TrainError && !port.aux.active());
    port.wire.statusFaults.clear();
    CHECK(port.pass(false) == DpDiscoveryStatus::Ignored);   // the sleep finds nothing to close
    CHECK(port.pan(pin, false) == DpDiscoveryStatus::Ignored);
  }
  port.retired();
}

void hubSequence(unsigned pin, bool flip, bool unplugMonitorFirst)
{
  PortBench port(flip);
  port.charging.hub = true;
  CHECK(port.charging.untilOn() && port.charging.bus == 9000);
  CHECK(port.usb3(true));
  const unsigned resets = port.usbBoard.phyResets;
  CHECK(port.pan(pin) == DpDiscoveryStatus::Trained && port.discovery.training.link.lanes == 2);
  port.connect(148500000);
  CHECK(port.usbBoard.usb3Up() && port.usbBoard.phyResets == resets && port.charging.bus == 9000);   // the display joined a running link
  CHECK(port.charging.icl == 2000 && port.charging.fcc == 4000);   // this charger lists 2 A (W-492)

  if (unplugMonitorFirst) {
    CHECK(port.pan(pin, false) == DpDiscoveryStatus::Disconnected);
    CHECK(port.pan(pin) == DpDiscoveryStatus::Trained);
    port.connect(148500000);
    CHECK(port.pan(pin, false) == DpDiscoveryStatus::Disconnected);
    CHECK(port.usbBoard.usb3Up() && port.usbBoard.phyResets == resets);
    port.charging.ticks(2);
    CHECK(port.charging.bus == 9000 && port.charging.contract.valid);
  }
  port.charging.sleeping = true;
  port.charging.ticks(4);
  CHECK(port.charging.bus == 5000 && !port.charging.link.st.hold_awake);
  if (unplugMonitorFirst) {
    CHECK(port.pass(false) == DpDiscoveryStatus::Ignored);
  } else {
    // The DPU cannot let go while its shared clock is still raised: the link stays, and with it the PHY, until it can.
    port.display.holdClocks = true;
    CHECK(port.pass(false) == DpDiscoveryStatus::RouteError);
    CHECK(port.aux.restorePending() && port.display.shared && port.wire.claimed);
    CHECK(!port.aux.close() && port.aux.restorePending() && port.display.shared && port.wire.claimed);
    port.display.holdClocks = false;
    CHECK(port.display.held == 2 && port.aux.close());
  }
  port.retired();
  CHECK(port.usbBoard.usb3Up() && port.usb3(false));
  setCable(port.charging, false);
  port.charging.sleeping = false;
  ++port.charging.wakes;
  port.charging.tick();
  CHECK(!port.charging.contract.connected && port.pan(pin, false) == DpDiscoveryStatus::Ignored);
}

// The dock's supply goes and comes back on the same cable: the power roles change, the pins do not.
void hubPowerRoleSwap(bool flip)
{
  using namespace pianopower::test;
  PortBench port(flip);
  port.charging.hub = true;
  CHECK(port.charging.untilOn() && port.usb3(true));
  CHECK(port.pan(4) == DpDiscoveryStatus::Trained);
  port.connect(148500000);
  const auto scanout = port.display.session.generation();
  const auto claims = port.wire.claimCount;
  port.charging.port.sourceSeen = false;
  port.charging.port.sinkSeen = port.charging.provider = true;
  port.charging.bus = 5000;
  port.charging.tick();
  CHECK(port.charging.link.plan.own_bus && !port.charging.link.plan.charge && !port.charging.contract.valid);
  CHECK(port.pass() == DpDiscoveryStatus::Ignored && port.ticket.current());

  auto wall = fixedOnly();
  wall.fw[1][2] = wall.fixed9RdoMa = 3000;
  setCable(port.charging, true, wall, true);
  CHECK(port.charging.untilOn() && port.charging.bus == 9000);
  CHECK(port.pass() == DpDiscoveryStatus::Ignored && port.ticket.current());
  CHECK(port.display.scanout.head().generation == scanout && port.wire.claimCount == claims && port.usbBoard.usb3Up());
  CHECK(port.charging.contract.valid && port.charging.link.st.hv == PIANO_CHG_HV_ON);
  port.retire();
  CHECK(port.usb3(false));
}

void hubPdRamp(bool flip)
{
  using namespace pianopower::test;
  PortBench port(flip);
  setCable(port.charging, true, qc(PIANO_CHG_T_DCP), true);
  CHECK(port.usb3(true) && port.pan(4) == DpDiscoveryStatus::Trained);
  port.connect(148500000);

  pianousbc::Arbiter arbiter;
  arbiter.ucsi(port.sample(), port.charging.now);
  uint8_t pan[32]{0x0c, 0x80, 0, 0, 1, 0, 0, 0, 0x16, 0, 1, 0xff};
  pan[13] = flip;
  pan[14] = 3;
  pan[20] = 0x44;
  CHECK(arbiter.pan(pan, sizeof pan, port.charging.now));
  const auto arbiterEpoch = arbiter.epoch();
  const auto scanout = port.display.session.generation();
  const auto chargingGeneration = port.charging.contract.generation;
  port.charging.ch = fixedOnly();
  for (unsigned i = 0; i < 8 && port.charging.link.st.hv != PIANO_CHG_HV_ON; ++i) {
    port.charging.tick();
    arbiter.ucsi(port.sample(), port.charging.now);
    CHECK(arbiter.epoch() == arbiterEpoch && arbiter.plan().pan && arbiter.plan().hpd);
    CHECK(port.pass() == DpDiscoveryStatus::Ignored && port.ticket.current());
    CHECK(port.display.scanout.head().generation == scanout && port.usbBoard.usb3Up());
  }
  CHECK(port.charging.contract.generation != chargingGeneration);
  CHECK(port.charging.bus == 9000 && port.charging.link.st.hv == PIANO_CHG_HV_ON);
  port.retire();
  CHECK(port.usb3(false));
}

// The dock moves the display from two lanes to all four: not before the port's owner took USB 3 off them.
void hotDp4(bool flip)
{
  PortBench port(flip);
  port.charging.hub = true;
  CHECK(port.charging.untilOn() && port.usb3(true));
  CHECK(port.pan(4) == DpDiscoveryStatus::Trained);
  port.connect(148500000);
  CHECK(port.pan(5) == DpDiscoveryStatus::RouteError && !port.display.scanout.owned() && port.usbBoard.usb3Up());
  CHECK(port.usb3(false));
  port.aux.forget();
  CHECK(port.pass() == DpDiscoveryStatus::Trained && port.discovery.training.link.lanes == 4);
  port.connect(594000000);
  CHECK(port.charging.bus == 9000);
  port.retire();
}

void earlyPlugAndSleep()
{
  using pianodpd::Result;
  PortBench port(false);
  CHECK(port.pan(3) == DpDiscoveryStatus::Trained);
  const auto first = port.charging.now;
  while (port.charging.now - first < 65000) {
    CHECK(port.connectAttempt(594000000, false) == Result::busy && port.ticket.current());
    port.charging.now += 500;
  }
  port.display.ready = false;   // the DPU has not translated its display yet
  CHECK(port.connectAttempt(594000000) == Result::busy);
  CHECK(port.display.order.empty());
  port.display.ready = true;
  port.connect(594000000);
  const auto gen = port.display.session.generation();
  CHECK(port.pass(false) == DpDiscoveryStatus::Disconnected);
  port.retired();
  CHECK(port.pass() == DpDiscoveryStatus::Trained);
  port.connect(594000000);
  CHECK(port.display.session.generation() > gen);
  port.retire();
}

// A display that stays plugged over the sleep, alone or behind a dock whose USB 3 session ends and begins again around it.
void resumeAttached(bool hub)
{
  PortBench port(hub);
  port.charging.hub = hub;
  if (hub) CHECK(port.charging.untilOn() && port.usb3(true));
  CHECK(port.pan(hub ? 4 : 3) == DpDiscoveryStatus::Trained);
  port.connect(hub ? 148500000 : 594000000);
  const auto old = port.display.session.generation();
  CHECK(port.pass(false) == DpDiscoveryStatus::Disconnected);
  port.retired();
  if (hub) CHECK(port.usb3(false));
  CHECK(port.pass(false) == DpDiscoveryStatus::Ignored);
  CHECK(port.pass() == DpDiscoveryStatus::Trained);
  port.connect(hub ? 148500000 : 594000000);
  if (hub) CHECK(port.usb3(true) && port.display.scanout.head().generation);   // USB 3 joins the running display
  CHECK(port.display.session.generation() > old);
  port.retire();
}

} // namespace

// S36p28b (pad1, 2026-12-13): the VIA dock (pin D, USB 3 + DP 2 lanes) on a QMP window that returns each byte in all four lanes. The
// full-word PD_CTL read-back refused the route. Replays the captured frames: attach, HPD high, USB 3 ending first or last, the mux-0
// detach, a charger on the empty port, and the dock again.
void testByteLaneDock()
{
  using namespace pianodock20261213;
  boardmodel::Board board;
  boardmodel::Hal hal{board};
  pianousbhost::ComboPhy<boardmodel::Hal> phy(hal);
  Fake f;
  f.byteLanes = true;
  f.claimed = true;
  CHECK(f.read(kPhy + 0x18) == 0x02020202u);
  f.claimed = false;
  f.owner = &phy;
  prepareEdid(f, 1);
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  Port port;
  PortEvent work;
  DpTrainingTicket ticket;
  DpDiscovery result;
  for (bool usbFirst : {true, false}) {
    CHECK(phy.on(pianousbhost::kPhyUsb3, false, false));
    port.notify(kPanAttach);
    CHECK(port.pass(work, ticket) && engine.trainingEvent(1, work, ticket, result) == DpDiscoveryStatus::Ignored);
    port.notify(kPanHpdHigh);
    CHECK(port.pass(work, ticket) && engine.trainingEvent(1, work, ticket, result) == DpDiscoveryStatus::Trained);
    CHECK(!result.restorePending && combo.failure() == nullptr && combo.mode() == DpComboMode::Usb3PlusDp2Lane);
    CHECK(result.edid.modeCount == 1 && result.training.link.lanes == 2 && board.usb3Up());
    if (usbFirst) {
      phy.off(pianousbhost::kPhyUsb3);
      CHECK(!board.usb3Up() && engine.trained() && !phy.fits(true, false));
    }
    port.notify(kPanDetach);
    CHECK(port.pass(work, ticket) && engine.trainingEvent(1, work, ticket, result) == DpDiscoveryStatus::Disconnected);
    CHECK(!result.restorePending && combo.restoreFailure() == nullptr && board.usb3Up() == !usbFirst);
    checkUsbRestored(f, combo);
    phy.off(pianousbhost::kPhyUsb3);
    CHECK(phy.fits(true, true));
    CHECK(port.pass(work, ticket) && engine.trainingEvent(1, work, ticket, result) == DpDiscoveryStatus::Ignored);
  }
}

struct ObsCapture {
  std::vector<std::string> lines;
  uint64_t ms = 0;
  static void line(void *ctx, const char *text) { static_cast<ObsCapture *>(ctx)->lines.emplace_back(text); }
  static uint64_t nowMs(void *ctx) { return static_cast<ObsCapture *>(ctx)->ms; }
  size_t count(const std::string &exact) const
  {
    return size_t(std::count(lines.begin(), lines.end(), exact));
  }
  size_t containing(const std::string &needle) const
  {
    return size_t(std::count_if(lines.begin(), lines.end(), [&](const std::string &l) { return l.find(needle) != std::string::npos; }));
  }
  const std::string *find(const std::string &needle) const
  {
    for (const auto &l : lines)
      if (l.find(needle) != std::string::npos) return &l;
    return nullptr;
  }
  static std::string hex(const uint8_t *bytes, size_t length)
  {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < length; ++i) {
      out.push_back(digits[bytes[i] >> 4]);
      out.push_back(digits[bytes[i] & 15]);
    }
    return out;
  }
};

void testSinkPowerWake()
{
  const auto capsReads = [](const Fake &f) {
    return std::count_if(f.requests.begin(), f.requests.end(),
                         [](const Transfer &r) { return !r.i2c() && r.read && r.address == 0 && r.size == 16; });
  };
  const auto powerWrites = [](const Fake &f, uint8_t state) {
    return std::count_if(f.requests.begin(), f.requests.end(), [state](const Transfer &r) {
      return !r.i2c() && !r.read && r.address == 0x600 && r.size == 1 && !r.payload.empty() &&
             (r.payload[0] & kDpSetPowerStateMask) == state;
    });
  };
  {
    // A sink in D3 that answers only its SET_POWER register until 1 ms after the D0 write: read/modify/write D0 preserving
    // the other bits, settle, verify by read-back, then read capabilities/EDID and train.
    Fake f;
    prepareEdid(f, 1);
    f.d3Only = true;
    f.dpcd[0x600] = 0x42; // D3 (bits 2:0 = 2) with an unrelated bit 6 set
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
    CHECK(result.powerWakeRead && result.powerBeforeRead && result.powerBefore == 0x42 && result.powerWakeVerified &&
          result.powerWakeStatus == DpAuxStatus::Ack && result.capsRetries == 0);
    CHECK(f.dpcd[0x600] == 0x41 && powerWrites(f, kDpSetPowerD0) == 1);
    size_t wakeWrite = f.requests.size(), firstCaps = f.requests.size();
    for (size_t i = 0; i < f.requests.size(); ++i) {
      const Transfer &r = f.requests[i];
      if (!r.i2c() && !r.read && r.address == 0x600 && r.size == 1 && (r.payload[0] & kDpSetPowerStateMask) == kDpSetPowerD0)
        wakeWrite = i;
      if (r.address == 0 && r.size == 16 && r.read) {
        firstCaps = i;
        break;
      }
    }
    CHECK(wakeWrite < firstCaps && firstCaps < f.requests.size());
    CHECK(f.requests[firstCaps].started >= f.requests[wakeWrite].started + 1000);
    CHECK(engine.sendVideo());
    // Stream stop: the reference order is push idle, then D3, then mainlink disable and PHY power off.
    CHECK(engine.close());
    CHECK(f.dpcd[0x600] == 0x42 && powerWrites(f, kDpSetPowerD3) == 1);
    CHECK(f.d3Mainlink != UINT32_MAX && (f.d3Mainlink & 1) && f.d3State == 0x100);
    checkUsbRestored(f, combo);
  }
  {
    // The reference retry: the first D0 write is NACKed; the next one wakes the sink within the three attempts.
    Fake f;
    prepareEdid(f, 1);
    f.d3Only = true;
    f.dpcd[0x600] = 0x02;
    f.wakeWriteFailures = 1;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::Trained);
    CHECK(powerWrites(f, kDpSetPowerD0) == 2 && f.dpcd[0x600] == 0x01 && result.powerWakeVerified);
    const size_t before = f.requests.size();
    CHECK(engine.close());
    CHECK(f.requests.size() > before && powerWrites(f, kDpSetPowerD3) == 1);
    checkUsbRestored(f, combo);
  }
  for (unsigned readablePowerSamples : {0u, 1u}) {
    // An awake receiver works even when SET_POWER itself or only its readback NACKs.
    Fake f;
    prepareEdid(f, 1);
    f.dpcd[0x600] = kDpSetPowerD0;
    f.powerReadsBeforeNack = readablePowerSamples;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::Trained);
    CHECK(result.capsRetries == 0 && capsReads(f) == 1);
    CHECK(result.powerBeforeRead == (readablePowerSamples != 0));
    CHECK(!result.powerWakeVerified && result.powerWakeStatus == DpAuxStatus::Nack);
    CHECK(powerWrites(f, kDpSetPowerD0) == (readablePowerSamples ? 3 : 0));
    CHECK(engine.sendVideo());
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    // A sink stuck in D3 also NACKs receiver caps. Exhaust the caps window and restore the route.
    Fake f;
    prepareEdid(f, 1);
    f.d3Only = true;
    f.stuckInD3 = true;
    f.dpcd[0x600] = 0x02;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    DpDiscovery result;
    const auto status = engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result);
    CHECK(status == DpDiscoveryStatus::CapsError && result.training.status == DpTrainStatus::AuxError);
    CHECK(result.powerWakeStatus == DpAuxStatus::IoError && result.capsRetries == kSinkCapsRetries);
    CHECK(powerWrites(f, kDpSetPowerD0) == 3 * (kSinkCapsRetries + 1) &&
          capsReads(f) == kAuxAttempts * (kSinkCapsRetries + 1));
    CHECK(f.us >= 1000 * 3 * (kSinkCapsRetries + 1) && !engine.active() && !result.restorePending);
    checkUsbRestored(f, combo);
  }
  {
    // DPCD < 1.1: the reference gate skips SET_POWER entirely, on power-up and on close.
    Fake f;
    prepareEdid(f, 1);
    f.dpcd[0] = 0x10;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::Trained);
    CHECK(result.powerWakeVerified);
    const auto anyPower = [](const Fake &f) {
      return std::any_of(f.requests.begin(), f.requests.end(), [](const Transfer &r) {
        return !r.i2c() && r.address == 0x600;
      });
    };
    CHECK(!anyPower(f));
    CHECK(engine.close());
    CHECK(!anyPower(f));
    checkUsbRestored(f, combo);
  }
}

void testObservationDiscovery()
{
  Fake f;
  prepareEdid(f, 2);
  f.dpcd[0x600] = 0x05; // The main link is in D3 and AUX still answers.
  f.dpcd[0x205] = 0x02;
  ObsCapture obs;
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  engine.setObserver(ObsCapture::line, &obs, ObsCapture::nowMs);
  DpTrainingHpd hpd;
  const auto plug = event(3, false);
  const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
  DpDiscovery result;
  CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
  CHECK(result.generation == ticket.generation && result.edidLength == 256);
  CHECK(result.powerBeforeRead && result.powerBefore == 0x05 && result.powerAfterRead && result.powerAfter == 0x01);
  CHECK(result.powerWakeVerified && f.dpcd[0x600] == 0x01);
  CHECK(result.linkStatusAfter.aux == DpAuxStatus::Ack && result.linkStatusAfter.sinkStatusAux == DpAuxStatus::Ack);
  CHECK(std::count_if(f.requests.begin(), f.requests.end(), [](const Transfer &req) {
    return req.address == 0x600 && !req.read && !req.payload.empty() && req.payload[0] == 0x01;
  }) == 1);
  CHECK(dpSinkPowerName(0x81) == std::string_view("D0") && dpSinkPowerName(0x06) == std::string_view("unchanged/unknown"));
  for (const auto &line : obs.lines) CHECK(!line.empty() && line.size() <= kDpObsLineMax);
  const std::string route = "D3 obs route " + std::to_string(ticket.generation);
  CHECK(obs.count(route + " edid block 0/2 checksum ok raw " + ObsCapture::hex(f.edid.data(), 128)) == 1);
  CHECK(obs.count(route + " edid block 1/2 checksum ok raw " + ObsCapture::hex(f.edid.data() + 128, 128)) == 1);
  CHECK(obs.containing(" edid block ") == 2);
  CHECK(obs.count(route + " edid: 2 block(s), base preferred-feature bit1 1, first DTD mode 0, 1 admitted of 1 parsed timings") == 1);
  const auto *mode = obs.find(route + " edid mode 1/1:");
  CHECK(mode && mode->find(" dtd 1920x1080 pixel_khz 148500 h(a 1920 t 2200 s 44 bp 148 fp 88 +) v(a 1080 t 1125 s 5 bp 36 fp 4 +) "
                           "refresh 148500000/2475000 Hz preferred admitted 1920x1080@60") != std::string::npos);
  CHECK(obs.count(route + " DPCD 0x600 before training: 0x05 (D3, AUX on)") == 1);
  CHECK(obs.count(route + " DPCD 0x600 after training: 0x01 (D0)") == 1);
  std::array<uint8_t, 4> snk{};
  for (size_t i = 0; i < snk.size(); ++i) snk[i] = f.dpcd[0x200 + i];
  CHECK(obs.containing(route + " DPCD 0x200-0x203 after training: raw " + ObsCapture::hex(snk.data(), snk.size()) +
                       "; sink_count 0; service_vector 0x00; lane_status 0x77 0x77 (lane0 0x7 lane1 0x7 lane2 0x7 lane3 0x7); "
                       "0x204 unsampled (clear-on-read); 0x205 0x02") == 1);
  CHECK(std::none_of(f.requests.begin(), f.requests.end(), [](const Transfer &req) {
    return req.read && req.address <= 0x204 && req.address + req.size > 0x204 && req.address != 0x202;
  }));
  // The same generation's repeat event logs nothing new.
  const size_t lines = obs.lines.size();
  CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Ignored && obs.lines.size() == lines);
  // A new connection generation logs its own EDID, power and link readings once.
  const auto unplug = event(3, false, false);
  CHECK(engine.trainingEvent(1, unplug, {hpd, hpd.observe(unplug)}, result) == DpDiscoveryStatus::Disconnected);
  checkUsbRestored(f, combo);
  const auto plug2 = event(3, false);
  const DpTrainingTicket ticket2{hpd, hpd.observe(plug2)};
  CHECK(ticket2.generation != ticket.generation);
  CHECK(engine.trainingEvent(1, plug2, ticket2, result) == DpDiscoveryStatus::Trained);
  const std::string route2 = "D3 obs route " + std::to_string(ticket2.generation);
  CHECK(obs.count(route2 + " edid block 0/2 checksum ok raw " + ObsCapture::hex(f.edid.data(), 128)) == 1);
  CHECK(obs.containing(" edid block ") == 4);
  CHECK(obs.containing(route2 + " DPCD 0x600 before training: 0x02 (D3)") == 1);
  CHECK(obs.containing(route2 + " DPCD 0x200-0x203 after training: raw ") == 1);
  CHECK(engine.close());
  checkUsbRestored(f, combo);
}

// The steps of one discovery, for the problem report (DpWay.h): each when it is reached, none beyond the one that failed.
void testDiscoverySteps()
{
  struct Case { bool caps, edid; std::vector<DpStep> steps; DpDiscoveryStatus status; };
  const Case cases[] = {
    {true, true, {DpStep::Route, DpStep::Aux, DpStep::Edid}, DpDiscoveryStatus::Trained},
    {true, false, {DpStep::Route, DpStep::Aux}, DpDiscoveryStatus::EdidError},
    {false, true, {DpStep::Route}, DpDiscoveryStatus::CapsError},
  };
  for (const auto &c : cases) {
    Fake f;
    prepareEdid(f, 2);
    if (!c.edid) f.edid[0] ^= 0xff;
    if (!c.caps) f.dpcd[0] = f.dpcd[0x2200] = 0;   // DPCD revision 0: no receiver
    struct Steps { ObsCapture obs; std::vector<DpStep> seen; } steps;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    engine.setObserver([](void *p, const char *text) { ObsCapture::line(&static_cast<Steps *>(p)->obs, text); }, &steps,
                       [](void *p) { return ObsCapture::nowMs(&static_cast<Steps *>(p)->obs); },
                       [](void *p, DpStep s) { static_cast<Steps *>(p)->seen.push_back(s); });
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == c.status);
    CHECK(steps.seen == c.steps);
    CHECK(engine.close());
  }
}

void testObservationEdidModes()
{
  // Base DTD 1080p60 and a CTA block with SVDs 97 (4K60), 95 (4K30) and 16 (1080p60, a duplicate of the DTD).
  Fake f;
  prepareEdid(f, 2);
  const uint8_t cta[] = {2, 3, 8, 0, 0x43, 97, 95, 16};
  std::copy(std::begin(cta), std::end(cta), f.edid.begin() + 128);
  sealEdid(f.edid.data() + 128);
  ObsCapture obs;
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  engine.setObserver(ObsCapture::line, &obs, ObsCapture::nowMs);
  DpTrainingHpd hpd;
  const auto plug = event(4, true); // two lanes at HBR2: 8.64 Gbit/s payload
  const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
  DpDiscovery result;
  CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
  CHECK(result.training.link.lanes == 2 && result.training.link.rateKhz == kDpHbrKhz);
  CHECK(result.edid.modeCount == 4);
  const std::string route = "D3 obs route " + std::to_string(ticket.generation);
  const auto *first = obs.find(route + " edid mode 1/4:");
  CHECK(first && first->find(" dtd 1920x1080 pixel_khz 148500 ") != std::string::npos &&
        first->find(" preferred admitted 1920x1080@60") != std::string::npos);
  const auto *uhd60 = obs.find(route + " edid mode 2/4:");
  CHECK(uhd60 && uhd60->find(" vic 97 3840x2160 pixel_khz 594000 ") != std::string::npos &&
        uhd60->find(" refused at dp-modes: !modeFits(RGB8 bandwidth)") != std::string::npos);
  const auto *uhd30 = obs.find(route + " edid mode 3/4:");
  CHECK(uhd30 && uhd30->find(" vic 95 3840x2160 pixel_khz 297000 ") != std::string::npos &&
        uhd30->find(" admitted 3840x2160@30") != std::string::npos);
  const auto *dup = obs.find(route + " edid mode 4/4:");
  CHECK(dup && dup->find(" vic 16 1920x1080 pixel_khz 148500 ") != std::string::npos &&
        dup->find(" refused at dp-modes: duplicate of an earlier admitted timing") != std::string::npos);
  CHECK(obs.containing(route + " edid: 2 block(s), base preferred-feature bit1 1, first DTD mode 0, 2 admitted of 4 parsed timings") == 1);
  for (const auto &line : obs.lines) CHECK(!line.empty() && line.size() <= kDpObsLineMax);
  CHECK(engine.close());
  checkUsbRestored(f, combo);
}

void testObservationReadFailures()
{
  {
    Fake f;
    prepareEdid(f, 1);
    f.dpcd[0x600] = 0x02;
    f.d3Only = true;
    f.addressFaults[0x600] = Fault::Nack;
    ObsCapture obs;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    engine.setObserver(ObsCapture::line, &obs, ObsCapture::nowMs);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
    CHECK(result.training.status == DpTrainStatus::Trained && result.training.link.lanes == 4 &&
          result.training.link.rateKhz == kDpRbrKhz);
    // The NACKed wake read is retried in the caps window; the next power-up stage reads the original D3 state and verifies D0.
    CHECK(result.capsRetries == 1 && result.powerBeforeRead && result.powerBefore == 0x02 && result.powerAfterRead &&
          result.powerAfter == 0x01);
    CHECK(f.addressFaults.empty());
    CHECK(obs.containing("DPCD 0x600 before training: 0x02 (D3)") == 1);
    CHECK(obs.containing("DPCD 0x600 after training: 0x01 (D0)") == 1);
    CHECK(f.dpcd[0x102] == 0 && f.regs[kState] == 0 && f.claimCount == 1 && f.unclaimCount == 0);
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    Fake f;
    prepareEdid(f, 1);
    f.dpcd[0x600] = 0x02;
    f.addressFaults[0x200] = Fault::Nack;
    ObsCapture obs;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    engine.setObserver(ObsCapture::line, &obs, ObsCapture::nowMs);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
    CHECK(result.training.status == DpTrainStatus::Trained && result.training.link.lanes == 4 &&
          result.training.link.rateKhz == kDpRbrKhz && result.powerAfterRead);
    CHECK(result.linkStatusAfter.aux == DpAuxStatus::Nack && result.linkStatusAfter.sinkStatusAux == DpAuxStatus::Ack);
    CHECK(obs.containing("DPCD 0x200-0x203 after training: read failed (aux Nack); 0x204 unsampled (clear-on-read); 0x205 0x00") == 1);
    CHECK(f.dpcd[0x102] == 0 && f.regs[kState] == 0);
    CHECK(engine.sendVideo());
    f.addressFaults[0x205] = Fault::Nack;
    DpSinkStatusObs sink;
    engine.readSinkStatus(sink);
    CHECK(sink.aux == DpAuxStatus::Ack && sink.sinkStatusAux == DpAuxStatus::Nack);
    DpObsLine line;
    formatSinkStatusLine(line, DpObsContext{ticket.generation, 3}, "+1s after stream start", sink, 0x14);
    CHECK(std::string_view(line.text).ends_with("0x204 unsampled (clear-on-read); 0x205 read failed (aux Nack)"));
    CHECK(engine.trained() && engine.active());
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
}

void testIrqService()
{
  {
    // Healthy link + automated test request: EDID read answered with the last block checksum (0x261) and
    // DP_TEST_EDID_CHECKSUM_WRITE (0x260=0x04); another test request is ACKed (0x260=0x01); no retrain.
    Fake f;
    prepareEdid(f, 1);
    ObsCapture obs;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    engine.setObserver(ObsCapture::line, &obs, ObsCapture::nowMs);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
    engine.setSessionGeneration(7);
    CHECK(engine.sendVideo());
    auto irq = plug;
    irq.irq = true;
    f.dpcd[0x200] = 0;
    f.dpcd[0x201] = kDpAutomatedTestRequest;
    f.dpcd[0x202] = 0x77;
    f.dpcd[0x203] = 0x77;
    f.dpcd[0x204] = 0x01;
    f.dpcd[0x218] = kDpTestLinkEdidRead;
    const size_t before = f.requests.size();
    const unsigned claims = f.claimCount, unclaims = f.unclaimCount;
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    CHECK(f.claimCount == claims && f.unclaimCount == unclaims);
    CHECK(f.requests.size() == before + 4);
    CHECK(f.requests[before].address == 0x200 && f.requests[before].size == 8 && f.requests[before].read);
    CHECK(f.requests[before + 1].address == 0x218 && f.requests[before + 1].size == 1 && f.requests[before + 1].read);
    CHECK(f.requests[before + 2].address == 0x261 && !f.requests[before + 2].read &&
          f.requests[before + 2].payload[0] == f.edid[127]);
    CHECK(f.requests[before + 3].address == 0x260 && !f.requests[before + 3].read &&
          f.requests[before + 3].payload[0] == kDpTestEdidChecksumWrite);
    CHECK(f.dpcd[0x261] == f.edid[127] && f.dpcd[0x260] == kDpTestEdidChecksumWrite);
    CHECK(obs.containing("request 0x218 0x04 answered 0x260 0x04") == 1);
    f.dpcd[0x218] = 1u << 1; // video pattern test request: ACK, no retrain
    const size_t before2 = f.requests.size();
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    CHECK(f.requests.size() == before2 + 3);
    CHECK(f.requests[before2 + 1].address == 0x218 && f.requests[before2 + 2].address == 0x260 &&
          f.requests[before2 + 2].payload[0] == kDpTestAck && f.dpcd[0x260] == kDpTestAck);
    CHECK(f.claimCount == claims);
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    // Automated link-training request: ACK written first, then exactly one re-train; the link is healthy afterwards.
    Fake f;
    prepareEdid(f, 1);
    ObsCapture obs;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    engine.setObserver(ObsCapture::line, &obs, ObsCapture::nowMs);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
    engine.setSessionGeneration(7);
    CHECK(engine.sendVideo());
    auto irq = plug;
    irq.irq = true;
    f.dpcd[0x201] = kDpAutomatedTestRequest;
    f.dpcd[0x218] = kDpTestLinkTraining;
    f.dpcd[0x202] = 0x77;
    f.dpcd[0x203] = 0x77;
    f.dpcd[0x204] = 0x01;
    const unsigned claims = f.claimCount, unclaims = f.unclaimCount;
    const size_t before = f.requests.size();
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Trained);
    CHECK(f.claimCount == claims + 1 && f.unclaimCount == unclaims + 1);
    CHECK(f.requests[before].address == 0x200 && f.requests[before + 1].address == 0x218 &&
          f.requests[before + 2].address == 0x260 && f.requests[before + 2].payload[0] == kDpTestAck);
    const auto *line = obs.find("close+retrain (link training requested)");
    CHECK(line && line->find("request 0x218 0x01 answered 0x260 0x01") != std::string::npos);
    f.dpcd[0x201] = 0;
    f.dpcd[0x202] = 0x77;
    f.dpcd[0x203] = 0x77;
    f.dpcd[0x204] = 0x01;
    const unsigned claims2 = f.claimCount;
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    CHECK(f.claimCount == claims2);
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    // Repeated IRQ pulses for one latched request may retry the response. Only the first retires the stream.
    Fake f;
    prepareEdid(f, 1);
    f.clearTestOnResponse = true;
    f.testResponseNacks = 23 * kAuxAttempts;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
    CHECK(engine.sendVideo());
    auto irq = plug;
    irq.irq = true;
    f.dpcd[0x201] = kDpAutomatedTestRequest;
    f.dpcd[0x218] = kDpTestLinkTraining;
    const auto healthy = [&] {
      f.dpcd[0x202] = f.dpcd[0x203] = 0x77;
      f.dpcd[0x204] = 0x01;
    };
    const unsigned claims = f.claimCount;
    healthy();
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Trained);
    CHECK(engine.sendVideo() && engine.irqRetryPending());
    for (unsigned i = 0; i < 19; ++i) {
      healthy();
      CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
      CHECK(engine.trained() && f.regs[kState] == 0x80 && f.claimCount == claims + 1);
    }
    // A genuinely unhealthy sample still retrains while the test response is pending.
    healthy();
    f.dpcd[0x204] = 0;
    CHECK(engine.trainingEvent(1, irq, ticket, result, 0) == DpDiscoveryStatus::Ignored);
    CHECK(engine.trainingEvent(1, irq, ticket, result, 100) == DpDiscoveryStatus::Ignored);
    CHECK(engine.trainingEvent(1, irq, ticket, result, 200) == DpDiscoveryStatus::Trained);
    CHECK(f.claimCount == claims + 2);
    healthy();
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    CHECK(!engine.irqRetryPending());
    CHECK(!f.dpcd[0x201] && f.dpcd[0x260] == kDpTestAck && f.claimCount == claims + 2);
    f.dpcd[0x201] = kDpAutomatedTestRequest;
    healthy();
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Trained);
    CHECK(!f.dpcd[0x201] && f.claimCount == claims + 3);
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    // Lost alignment: one re-train; the next healthy IRQ does not re-train again.
    Fake f;
    prepareEdid(f, 1);
    ObsCapture obs;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    engine.setObserver(ObsCapture::line, &obs, ObsCapture::nowMs);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
    engine.setSessionGeneration(7);
    CHECK(engine.sendVideo());
    auto irq = plug;
    irq.irq = true;
    f.dpcd[0x201] = 0;
    f.dpcd[0x202] = 0x77;
    f.dpcd[0x203] = 0x77;
    f.dpcd[0x204] = 0x00; // both lanes equalized, interlane alignment lost
    const unsigned claims = f.claimCount;
    CHECK(engine.trainingEvent(1, irq, ticket, result, 0) == DpDiscoveryStatus::Ignored);
    CHECK(engine.trainingEvent(1, irq, ticket, result, 100) == DpDiscoveryStatus::Ignored);
    CHECK(engine.trainingEvent(1, irq, ticket, result, 200) == DpDiscoveryStatus::Trained);
    CHECK(f.claimCount == claims + 1 && f.unclaimCount == 1);
    CHECK(obs.containing("close+retrain (interlane alignment lost)") == 1);
    f.dpcd[0x202] = 0x77;
    f.dpcd[0x203] = 0x77;
    f.dpcd[0x204] = 0x01;
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    CHECK(f.claimCount == claims + 1);
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    // A verified identity change re-probes. A positive SST count alone does not.
    Fake f;
    prepareEdid(f, 1);
    f.dpcd[5] = 1; // downstream DisplayPort port present
    f.dpcd[7] = 0;
    f.dpcd[0x200] = 1;
    ObsCapture obs;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    engine.setObserver(ObsCapture::line, &obs, ObsCapture::nowMs);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
    engine.setSessionGeneration(7);
    CHECK(engine.sendVideo());
    auto irq = plug;
    irq.irq = true;
    f.dpcd[0x201] = 0;
    f.dpcd[0x202] = 0x77;
    f.dpcd[0x203] = 0x77;
    f.dpcd[0x204] = 0x01;
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    const auto edidChunks = [&] {
      return size_t(std::count_if(f.requests.begin(), f.requests.end(),
                                  [](const Transfer &r) { return r.i2c() && r.read; }));
    };
    const unsigned claims = f.claimCount;
    const size_t chunksBefore = edidChunks();
    f.dpcd[0x204] = 0x41; // DOWNSTREAM_PORT_STATUS_CHANGED with the link healthy
    f.edid[127] ^= 1;
    CHECK(engine.trainingEvent(1, irq, ticket, result, 0) == DpDiscoveryStatus::Ignored);
    CHECK(engine.irqRetryPending() && f.regs[kState] == 0x80 && f.claimCount == claims);
    f.dpcd[0x204] = 1; // The dock cleared the change bit on read.
    f.edid[127] ^= 1;
    CHECK(engine.trainingEvent(1, irq, ticket, result, 100) == DpDiscoveryStatus::Ignored);
    CHECK(!engine.irqRetryPending() && f.claimCount == claims);
    ++f.edid[12];
    sealEdid(f.edid.data());
    f.dpcd[0x204] = 0x41;
    CHECK(engine.trainingEvent(1, irq, ticket, result, 200) == DpDiscoveryStatus::Trained);
    CHECK(f.claimCount == claims + 1 && edidChunks() == chunksBefore + 32);
    CHECK(obs.containing("close+reprobe (downstream changed)") == 1);
    f.dpcd[0x204] = 0x01;
    f.dpcd[0x200] = 2; // Still SST.
    const unsigned claims2 = f.claimCount;
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    CHECK(f.claimCount == claims2 && !engine.irqRetryPending());
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    // Storm of 1000 serviced IRQs: bounded work per event, 4 log lines in the window, suppressed count reported.
    Fake f;
    prepareEdid(f, 1);
    ObsCapture obs;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    engine.setObserver(ObsCapture::line, &obs, ObsCapture::nowMs);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
    engine.setSessionGeneration(4);
    CHECK(engine.sendVideo());
    auto irq = plug;
    irq.irq = true;
    f.dpcd[0x201] = kDpAutomatedTestRequest;
    f.dpcd[0x218] = kDpTestLinkEdidRead;
    f.dpcd[0x202] = 0x77;
    f.dpcd[0x203] = 0x77;
    f.dpcd[0x204] = 0x01;
    const size_t before = f.requests.size();
    for (unsigned i = 0; i < 1000; ++i)
      CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    CHECK(f.requests.size() == before + 4000); // status read + 0x218 read + 0x261 write + 0x260 write each
    CHECK(obs.containing("irq_hpd:") == 4);
    obs.ms = 1000;
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    CHECK(obs.containing("irq_hpd:") == 6 && obs.containing("996 observation(s) suppressed") == 1);
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
}

void testObservationIrq()
{
  {
    Fake f;
    prepareEdid(f, 1);
    ObsCapture obs;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    engine.setObserver(ObsCapture::line, &obs, ObsCapture::nowMs);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
    engine.setSessionGeneration(5);
    CHECK(engine.sendVideo());
    f.dpcd[0x201] = 0x05;
    f.dpcd[0x202] = 0x77;
    f.dpcd[0x203] = 0x77;
    f.dpcd[0x204] = 0x81;
    f.dpcd[0x205] = 0x02;
    f.dpcd[0x200] = 0;
    const size_t beforeSnapshot = f.requests.size();
    DpSinkStatusObs sink;
    engine.readSinkStatus(sink);
    CHECK(sink.aux == DpAuxStatus::Ack && sink.sinkStatusAux == DpAuxStatus::Ack && f.dpcd[0x204] == 0x81);
    CHECK(f.requests.size() == beforeSnapshot + 2 && f.requests[beforeSnapshot].address == 0x200 &&
          f.requests[beforeSnapshot].size == 4 && f.requests.back().address == 0x205 && f.requests.back().size == 1);
    auto irq = plug;
    irq.irq = true;
    const size_t requests = f.requests.size();
    const auto linkStores = [&] {
      return size_t(std::count_if(f.stores.begin(), f.stores.end(),
                                  [](const std::pair<uint64_t, uint32_t> &s) { return s.first >= kLink && s.first < kLink + 0x770; }));
    };
    const size_t linkStoresBefore = linkStores();
    const unsigned claims = f.claimCount, unclaims = f.unclaimCount;
    const size_t lines = obs.lines.size();
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    CHECK(f.requests.size() == requests + 1 && f.requests.back().address == 0x200 && f.requests.back().size == 8);
    CHECK(f.dpcd[0x204] == 0x01);
    CHECK(linkStores() == linkStoresBefore && f.claimCount == claims && f.unclaimCount == unclaims && f.regs[kState] == 0x80 &&
          (f.regs[kMain] & 1));
    CHECK(obs.lines.size() == lines + 1);
    const std::string &line = obs.lines.back();
    CHECK(line.starts_with("D3 obs route 1 gen 5 irq_hpd: DPCD 0x200-0x207 raw 0005777781020000; sink_count 0; service_vector 0x05; "
                           "lane_status 0x77 0x77 (lane0 0x7 lane1 0x7 lane2 0x7 lane3 0x7); 0x204 0x81 (align 1 link_updated 1 "
                           "downstream_changed 0); 0x205 0x02; 0x206 0x00 0x207 0x00; link_equalized 1; "
                           "action: none (link healthy; ignored)"));
    CHECK(line.size() <= kDpObsLineMax);
    f.dpcd[0x201] = 0x01;
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    CHECK(obs.lines.back().find("service_vector 0x01") != std::string::npos && obs.lines.back().find("action: none") != std::string::npos);
    CHECK(linkStores() == linkStoresBefore && f.claimCount == claims);
    // Loss of interlane alignment takes today's existing retrain path; the line names it.
    f.dpcd[0x204] = 0x00;
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    CHECK(engine.trainingEvent(1, irq, ticket, result, 200) == DpDiscoveryStatus::Trained);
    CHECK(f.claimCount == claims + 1);
    CHECK(obs.containing("action: close+retrain (interlane alignment lost)") == 1);

    // An alternating-status storm keeps doing one health read per IRQ and shares the burst budget across sessions.
    engine.setSessionGeneration(6);
    CHECK(engine.sendVideo());
    const size_t stormRequests = f.requests.size(), stormLinkStores = linkStores();
    for (unsigned i = 0; i < 1000; ++i) {
      f.dpcd[0x201] = i % 2 ? 0x01 : 0x05;
      CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    }
    CHECK(f.requests.size() == stormRequests + 1000 && linkStores() == stormLinkStores);
    CHECK(f.claimCount == claims + 1 && f.unclaimCount == unclaims + 1 && obs.containing("irq_hpd:") == 4);

    // A new ticket while the old route is open takes the existing close/retrain path without a new IRQ status read.
    obs.ms = 999;
    hpd.observe(event(3, false, false));
    const DpTrainingTicket next{hpd, hpd.observe(plug)};
    CHECK(!ticket.current() && next.current());
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    const size_t reprobeRequests = f.requests.size();
    CHECK(engine.trainingEvent(1, irq, next, result) == DpDiscoveryStatus::Trained);
    CHECK(std::none_of(f.requests.begin() + reprobeRequests, f.requests.end(), [](const Transfer &req) {
      return req.read && req.address == 0x200 && req.size == 8;
    }));
    CHECK(obs.containing("irq_hpd:") == 4);
    obs.ms = 1000;
    CHECK(engine.trainingEvent(1, irq, next, result) == DpDiscoveryStatus::Ignored);
    CHECK(obs.containing("irq_hpd:") == 6 && obs.containing("1002 observation(s) suppressed") == 1);
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    // A missing IRQ status sample leaves a healthy stream running. The retry sees health without closing.
    Fake f;
    prepareEdid(f, 1);
    ObsCapture obs;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    engine.setObserver(ObsCapture::line, &obs, ObsCapture::nowMs);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
    engine.setSessionGeneration(9);
    CHECK(engine.sendVideo());
    f.dpcd[0x202] = 0x77;
    f.dpcd[0x203] = 0x77;
    f.dpcd[0x204] = 0x01;
    f.addressFaults[0x200] = Fault::Nack;
    auto irq = plug;
    irq.irq = true;
    const unsigned claims = f.claimCount, unclaims = f.unclaimCount;
    const size_t before = f.requests.size();
    CHECK(engine.trainingEvent(1, irq, ticket, result) == DpDiscoveryStatus::Ignored);
    CHECK(f.claimCount == claims && f.unclaimCount == unclaims && f.addressFaults.empty());
    CHECK(engine.irqRetryPending());
    CHECK(engine.trained() && f.regs[kState] == 0x80 && f.requests.size() == before + kAuxAttempts);
    const auto *failed = obs.find("irq_hpd: DPCD 0x200-0x207 read failed (aux Nack)");
    CHECK(failed && failed->find("action: retry") != std::string::npos);
    CHECK(engine.trainingEvent(1, irq, ticket, result, 100) == DpDiscoveryStatus::Ignored);
    CHECK(f.requests.size() == before + kAuxAttempts + 1 && f.claimCount == claims && f.regs[kState] == 0x80);
    CHECK(!engine.irqRetryPending());
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
}

int main()
{
  testRoutes();
  testAux();
  testEdid();
  testFallback();
  testRollback();
  testDefaultOff();
  testTrainingDiscovery();
  testTrainingDsc();
  testDscOnlyAndChosenStepDown();
  testHbr3ToHbr2DscStepDown();
  testTrainingFailures();
  testSinkCapsRetry();
  testTrainingFallback();
  testTrainingHpdDrop();
  testTrainingMailbox();
  testTrainingPllDrop();
  testDockPrefix();
  testDockCancellation();
  testTrainingBranch();
  testTrainingGate();
  testSinkPowerWake();
  testObservationDiscovery();
  testDiscoverySteps();
  testObservationEdidModes();
  testObservationReadFailures();
  testIrqService();
  testObservationIrq();
  testPortPasses();
  testDockCapture();
  testByteLaneDock();
  const unsigned before = checks;
  testStreamLifecycle();
  std::printf("Phase 2D end-to-end: %u checks, 32 generations, 0 failures\n", checks - before);
  const auto matrix = checks;
  chargerSwaps();
  for (bool flip : {false, true}) {
    for (unsigned pin : {3u, 5u})
      directDp(pin, flip);
    for (unsigned pin : {4u, 6u})
      for (bool monitorFirst : {false, true}) hubSequence(pin, flip, monitorFirst);
    hubPowerRoleSwap(flip);
    hubPdRamp(flip);
    hotDp4(flip);
  }
  earlyPlugAndSleep();
  resumeAttached(false);
  resumeAttached(true);
  std::printf("USB-C cable matrix: 26 sequences, %u checks, 0 failures\n", checks - matrix);
  std::printf("PianoDp AUX, combo PHY and live connector interlock host tests: %u checks, 0 failures\n", checks);
}
