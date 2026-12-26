// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpSession.h"
#include "DpuDpScanout.h"
#include "../../PianoDpu/tests/RamModel.h"
#include "../../NativeGopDisplay/GopDpHead.h"
#include "DpAuxEngine.h"
#include "DpConnector.h"
#include "UsbcObservation.h"
#include "ControllerLoan.h"
#include "PortRole.h"
#include "QmpPhy.h"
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
#include "../../PianoUsbHost/tests/QmpModel.h"

namespace {

// Physical addresses and on-wire values are the fixture's independent register spec.
constexpr uint64_t kAhbIrq = 0xaf54020, kAhbLinkIrq = 0xaf54024;
constexpr uint64_t kAux = 0xaf54200, kFifo = kAux + 0x34, kTrans = kAux + 0x38;
constexpr uint64_t kLink = 0xaf55000, kMain = kLink, kState = kLink + 4, kConfig = kLink + 8, kLane = kLink + 0x38;
constexpr uint64_t kQmp = 0x88e8000, kPll = kQmp + 0x3000, kPhy = kQmp + 0x3c00;
constexpr uint64_t kTxA = kQmp + 0x3400, kTxB = kQmp + 0x3800;
constexpr uint64_t kPipe = 0xa6f8808;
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
    {kPhy + 0x18, 2}, {kPipe, 0x4020}, {kAux + 0x30, 0x40},
    {kAux + 0x3c, 0x31}, {kAux + 0x40, 0xa5}, {kAhbIrq, 0x1000005}, {kAhbLinkIrq, 0x5},
  };
  std::map<uint32_t, uint8_t> dpcd;
  std::array<uint8_t, 512> edid{};
  std::deque<Fault> faults;
  std::deque<Fault> statusFaults;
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
  std::vector<std::pair<uint8_t, uint8_t>> dioStores;
  std::vector<DpResource> gets, puts;
  std::vector<std::pair<uint32_t, unsigned>> links;
  std::vector<uint32_t> states, pipeWrites;
  std::array<unsigned, unsigned(DpResource::Count)> votes{};
  std::array<unsigned, unsigned(DpResource::Count)> inherited{};
  std::array<uint64_t, unsigned(DpResource::Count)> readyAt{};
  DpResource failAcquire = DpResource::Count, failReady = DpResource::Count;
  uint64_t failRegister = 0, us = 0, irqAt = 0, sbuOffAt = 0, sbuOnAt = 0, pipeAt = 0;
  uint64_t pllAt = 0, phyAt = 0, glueDropsAt = UINT64_MAX;
  uint32_t failRegisterValue = 0;
  unsigned claimAttempts = 0, claimCount = 0, unclaimCount = 0;
  unsigned reads = 0, resets = 0, dioAttempts = 0, failDioAt = 0;
  bool zeroCaps = false;
  unsigned statusReads = 0, dropHpdAt = 0, capsDelays = 0, dropCapsAt = 0;
  size_t storesAtDrop = 0, requestsAtDrop = 0;
  DpTrainingHpd *trainingHpd = nullptr;
  PianoUsbComboLease *boardLease = nullptr;
  void (*replug)(Fake &) = nullptr;
  PortEvent unplug{};
  bool claimed = false, allowClaim = true, failDio = false, failDioRead = false;
  bool txStarted = false, rxReading = false, ddcOpen = false, readingDdc = false;
  bool forceFallback = false, requireAdjust = false, phyIrqSampled = false;
  bool dropDuringPllWait = false;
  bool holdIdle = false, holdMainlink = false;
  bool usb3Running = true;
  // SM8750's QMP window: 8-bit registers, a 32-bit load returns the byte in all four lanes (D1 survey: DP_COM mode 01010101,
  // pd_ctl 78787878), a store keeps the low byte.
  bool byteLanes = false;
  static bool qmpWindow(uint64_t reg) { return reg >= kQmp && reg < kQmp + 0x4000; }
  uint32_t qmpMask() const { return byteLanes ? 0xffu : ~0u; }
  uint8_t dioEnable = 0x98, dioSelect = 0x18, originalDioEnable = 0x98, originalDioSelect = 0x18;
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
      [](void *ctx, DpComboMode mode, bool flip) { return self(ctx).claim(mode, flip); },
      [](void *ctx) { self(ctx).unclaim(); },
      [](void *ctx, DpResource resource, uint32_t hz) { return self(ctx).acquire(resource, hz); },
      [](void *ctx, DpResource resource) { return self(ctx).ready(resource); },
      [](void *ctx, DpResource resource) {
        if (self(ctx).votes[unsigned(resource)]) self(ctx).release(resource);
        return true;
      },
      [](void *ctx, uint8_t address, uint8_t reg, uint8_t &value) {
        CHECK(self(ctx).claimed && address == 0x42 && (reg == 4 || reg == 5));
        if (self(ctx).failDioRead) return false;
        value = reg == 4 ? self(ctx).dioEnable : self(ctx).dioSelect;
        return true;
      },
      [](void *ctx, uint8_t address, uint8_t reg, uint8_t value) { return self(ctx).dio(address, reg, value); },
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

  bool claim(DpComboMode mode, bool flip)
  {
    CHECK(!claimed);
    ++claimAttempts;
    if (!allowClaim || (boardLease && !boardLease->claimDp(mode == DpComboMode::Usb3PlusDp2Lane, flip))) return false;
    ++claimCount;
    claimed = true;
    if (mode == DpComboMode::Dp4LaneOnly) usb3Running = false;
    if (other) CHECK(!other->hpd(reenter));
    return true;
  }

  void unclaim()
  {
    CHECK(claimed && (regs[kQmp] & qmpMask()) == (0x101 & qmpMask()) && regs[kQmp + 0x10] == 4 && regs[kQmp + 0x1c] == 0x30);
    CHECK(regs[kPhy + 0x18] == 2 && dioEnable == originalDioEnable && dioSelect == originalDioSelect);
    CHECK((regs[kPipe] & 0x109) == originalPipe);
    CHECK(std::none_of(votes.begin(), votes.end(), [](unsigned v) { return v; }));
    usb3Running = true;
    claimed = false;
    if (boardLease) boardLease->releaseDp();
    ++unclaimCount;
  }

  uint32_t originalPipe = 0;

  bool acquire(DpResource resource, uint32_t hz)
  {
    CHECK(claimed);
    if (resource == failAcquire) return false;
    const auto i = unsigned(resource);
    CHECK(votes[i]++ == 0);
    gets.push_back(resource);
    readyAt[i] = us + 500;
    if (resource == DpResource::LinkClocks) {
      CHECK(hz == 162000000 || hz == 270000000 || hz == 540000000);
      CHECK(regs[kPhy + 0x18] != 2 && us >= phyAt);
      activeHz = hz;
    } else CHECK(!hz);
    return true;
  }

  bool ready(DpResource resource) const
  {
    const auto i = unsigned(resource);
    return resource != failReady && !(resource == DpResource::UsbGlue && us >= glueDropsAt) &&
           (votes[i] || inherited[i]) && us >= readyAt[i];
  }

  void release(DpResource resource)
  {
    const auto i = unsigned(resource);
    CHECK(claimed && votes[i]-- == 1);
    if (resource == DpResource::AuxClocks || resource == DpResource::QmpClocks) {
      CHECK(regs[kPhy + 0x18] == 2);
      CHECK(!(regs[kMain] & 1));
    }
    if (resource == DpResource::LinkClocks) CHECK(!(regs[kMain] & 1));
    if (resource == DpResource::AuxClocks) CHECK(regs[kAux + 0x30] == 0x40);
    puts.push_back(resource);
  }

  bool dio(uint8_t address, uint8_t reg, uint8_t value)
  {
    CHECK(claimed && address == 0x42);
    ++dioAttempts;
    if (failDio || dioAttempts == failDioAt) return false;
    dioStores.emplace_back(reg, value);
    if (reg == 4) {
      if (!(value & 0x60)) sbuOffAt = us;
      else sbuOnAt = us;
      dioEnable = value;
    } else {
      CHECK(reg == 5 && !(dioEnable & 0x60) && us - sbuOffAt >= 35);
      dioSelect = value;
    }
    return true;
  }

  void checkGate(uint64_t reg) const
  {
    if (reg >= kAux && reg < kLink)
      CHECK(ready(DpResource::AuxClocks));
    else if (reg == kAhbIrq)
      CHECK(ready(DpResource::AuxClocks));
    else if (reg == kAhbLinkIrq || (reg >= kLink && reg < kLink + 0x1000))
      CHECK(ready(DpResource::LinkClocks));
    else if (reg == kPipe)
      CHECK(ready(DpResource::UsbGlue) && !usb3Running);
    else
      CHECK(reg >= kQmp && reg < kQmp + 0x4000 && ready(DpResource::QmpClocks) && ready(DpResource::QmpDomain));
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
    if (reg == kQmp + 0) {
      CHECK(regs[kQmp + 0x1c] & 1);
      if ((value & 3) == 2) CHECK((regs[kPipe] & 0x109) == 9);
      if ((value & 3) == 3) CHECK(usb3Running);
    }
    if (reg == kPipe) {
      CHECK((value & ~0x109) == (regs[kPipe] & ~0x109));
      if (!pipeWrites.empty()) CHECK(us - pipeAt >= 100 || (value & 0x100));
      pipeAt = us;
      pipeWrites.push_back(value & 0x109);
    }
    if (reg == kState && value) {
      CHECK(regs[kMain] & 1);
      states.push_back(value);
      if (value == 0x100 && !holdIdle) regs[kAhbLinkIrq] |= 8;
    }
    if (reg == kTrans && (value & kGo)) {
      CHECK(regs[kTrans] == 0 && irqClearStep == 3 && (regs[kAux + 0x30] & 1));
      CHECK((dioEnable & 0x60) && us - sbuOnAt >= 15);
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
    if (!script.empty()) script.pop_front();
    if (!req.i2c()) {
      const auto it = addressFaults.find(req.address);
      if (it != addressFaults.end()) {
        fault = it->second;
        addressFaults.erase(it);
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
      const bool recovery = !(forceFallback && activeHz == 540000000) &&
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
  CHECK(!f.claimed && f.usb3Running && combo.mode() == DpComboMode::UsbOnly);
  CHECK(f.claimCount == f.unclaimCount);
  CHECK(f.gets.size() == f.puts.size());
  CHECK(f.regs.at(kPhy + 0x18) == 0x02 && f.regs.at(kAux + 0x30) == 0x40);
  CHECK(f.regs.at(kAhbIrq) == 0x1000005 && f.regs.at(kAhbLinkIrq) == 5);
  CHECK(f.regs.at(kAux + 0x3c) == 0x31 && f.regs.at(kAux + 0x40) == 0xa5);
  CHECK(f.dioEnable == f.originalDioEnable && f.dioSelect == f.originalDioSelect);
}

void testRoutes()
{
  for (unsigned pin : {3u, 4u, 5u, 6u}) {
    for (bool reversed : {false, true}) {
      Fake f;
      const bool four = pin == 3 || pin == 5;
      if (!four) {
        f.inherited[unsigned(DpResource::QmpDomain)] = 1;
        f.inherited[unsigned(DpResource::QmpClocks)] = 1;
        f.inherited[unsigned(DpResource::UsbGlue)] = 1;
      }
      f.requireAdjust = true;
      if (pin == 5) f.dpcd[3] = 0x80; // TPS4.
      if (pin == 6) f.dpcd[2] &= ~0x40; // TPS2.
      DpComboPhy combo(f.ops());
      DpAuxEngine engine(2, combo), second(2, combo);
      f.other = &second;
      f.reenter = event(pin, reversed);
      CHECK(engine.hpd(f.reenter));
      CHECK(combo.mode() == (four ? DpComboMode::Dp4LaneOnly : DpComboMode::Usb3PlusDp2Lane));
      CHECK(f.regs[kQmp] == (four ? 0x102 : 0x103));
      CHECK(f.regs[kQmp + 0x10] == (reversed ? 7u : 6u));
      CHECK(f.regs[kQmp + 0x1c] == (four ? 0x3c : 0x30));
      CHECK(f.regs[kPhy + 0x1c] == (reversed ? 0x4cu : 0x5cu));
      CHECK(f.dioEnable == (four ? 0xe0 : 0xf8));
      CHECK(f.dioSelect == ((four ? 0 : 0x18) | (reversed ? 0x60 : 0)));
      CHECK(f.dioStores.front() == (std::pair<uint8_t, uint8_t>{4, 0x98}));
      CHECK(f.regs[kPipe] == (four ? 0x4029u : 0x4020u));
      CHECK(f.usb3Running == !four);
      const size_t stores = f.stores.size();
      CHECK(engine.hpd(f.reenter) && !second.hpd(f.reenter) && f.stores.size() == stores);

      const auto trained = engine.train();
      CHECK(trained.status == DpTrainStatus::Trained && trained.attempts == 1);
      CHECK(trained.link.rateKhz == 540000 && trained.link.lanes == (four ? 4u : 2u));
      CHECK(f.regs[kPhy + 0x18] == (four ? 0x7du : reversed ? 0x6du : 0x75u));
      CHECK(f.regs[kPhy + 0x70] == 2 && f.regs[kLane] == 0xe4);
      CHECK(f.regs[kConfig] == (four ? 0x4177u : 0x4157u));
      CHECK(f.regs[kMain] == 0x2000001 && f.regs[kState] == 0 && f.dpcd[0x102] == 0);
      CHECK(f.states == (std::vector<uint32_t>{1, pin == 5 ? 8u : pin == 6 ? 2u : 4u}));
      DpQmpPhySettings settings;
      CHECK(lookupDpQmpPhy(kDpHbr2Khz, {1, 1}, settings));
      for (uint64_t bank : {kTxA, kTxB}) {
        CHECK(f.regs[bank + 0x14] == (settings.swing | 0x20u));
        CHECK(f.regs[bank + 0x0c] == (settings.preemphasis | 0x20u));
      }

      CHECK(engine.sendVideo() && f.regs[kState] == 0x80);
      if (four) f.regs[kPipe] |= 0x8000; // Shared unrelated bit changes while the lease is held.
      CHECK(engine.hpd(event(pin, reversed, false)));
      CHECK(f.states.back() == 0x100 && f.regs[kState] == 0 && !(f.regs[kMain] & 1));
      CHECK(f.regs[kPipe] == (four ? 0xc020u : 0x4020u));
      CHECK(f.pipeWrites == (four ? std::vector<uint32_t>{0x100, 0x109, 9, 0x109, 0x100, 0} : std::vector<uint32_t>{}));
      CHECK(f.dioStores[3] == (std::pair<uint8_t, uint8_t>{4, four ? 0x80u : 0x98u}));
      CHECK(f.inherited[unsigned(DpResource::QmpClocks)] == unsigned(!four));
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
    const bool retry = test.second == DpAuxStatus::Timeout || test.second == DpAuxStatus::Defer;
    f.faults.assign(retry ? 4 : 1, test.first);
    const size_t before = f.requests.size();
    const uint64_t start = f.us;
    output.fill(0xee);
    CHECK(engine.auxRead(addr, output.data(), output.size()) == test.second);
    CHECK(f.requests.size() - before == (retry ? 4u : 1u) && f.faults.empty());
    if (test.first == Fault::NoIrq) CHECK(f.us - start == 4 * 251000 + 3 * 400);
    CHECK(std::all_of(output.begin(), output.end(), [](uint8_t b) { return b == 0xee; }));
  }
  CHECK(f.resets == 8);
  f.faults = {Fault::Defer, Fault::Timeout};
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
  CHECK(trained.status == DpTrainStatus::Trained && trained.attempts == 6);
  const std::vector<std::pair<uint32_t, unsigned>> expected{
    {540000000, 4}, {270000000, 4}, {162000000, 4}, {540000000, 2}, {270000000, 2}, {162000000, 2},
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
  for (DpResource resource : {DpResource::QmpDomain, DpResource::QmpClocks, DpResource::UsbGlue,
                              DpResource::DioBus, DpResource::AuxClocks, DpResource::LinkClocks}) {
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
  for (unsigned failAt : {1u, 2u, 3u}) {
    Fake f;
    f.failDioAt = failAt;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    CHECK(!engine.hpd(event(3, false)));
    checkUsbRestored(f, combo);
  }
  {
    Fake f;
    f.failDioRead = true;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    CHECK(!engine.hpd(event(3, false)) && f.dioStores.empty());
    checkUsbRestored(f, combo);
  }
  {
    Fake f;
    f.regs[kPipe] |= 9; // USB owner was using UTMI beforehand.
    f.originalPipe = 9;
    f.dioEnable = f.originalDioEnable = 0x80; // Data switch was parked by its owner.
    f.dioSelect = f.originalDioSelect = 0x00;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo), next(2, combo);
    CHECK(engine.hpd(event(3, false)));
    f.failDio = true;
    CHECK(!engine.close() && f.claimed && f.regs[kPhy + 0x18] == 2);
    CHECK(!next.hpd(event(4, true)));
    f.failDio = false;
    CHECK(engine.close() && f.pipeWrites.empty());
    CHECK(next.hpd(event(4, true)) && next.hpd(event(3, true)) && next.close());
    checkUsbRestored(f, combo);
  }
  {
    Fake f;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    CHECK(engine.hpd(event(3, false)));
    f.glueDropsAt = f.us;
    CHECK(!engine.close() && f.claimed && !f.usb3Running && f.regs[kPipe] == 0x4029);
    f.glueDropsAt = UINT64_MAX;
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    Fake f;
    // The PIPE switch starts after the five 500 us acquisitions.
    f.glueDropsAt = 2550;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    CHECK(!engine.hpd(event(3, false)) && f.claimed && f.regs[kPipe] == 0x4120);
    CHECK(f.dioStores.empty() && f.regs[kQmp] == 0x101);
    f.glueDropsAt = UINT64_MAX;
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
    CHECK(f.stores.empty() && f.dioStores.empty() && f.gets.empty() && !f.reads && !f.claimCount);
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

void testPanRoute()
{
  static Fake *active;
  static unsigned completions;
  for (bool fail : {true, false}) {
    Fake f;
    active = &f;
    prepareEdid(f, 1);
    f.failDioAt = fail ? 1 : 0;
    auto plug = event(3, true);
    plug.panSequence = 91;
    plug.routeDone = [](uint32_t sequence, int routed) {
      CHECK(sequence == 91 && active->dioAttempts && active->requests.empty());
      CHECK(bool(routed) == !active->failDioAt);
      ++completions;
    };
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    DpDiscovery result;
    const auto status = engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result);
    CHECK((status == DpDiscoveryStatus::RouteError) == fail);
    CHECK(engine.close());
  }
  CHECK(completions == 2);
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
      CHECK(status == DpDiscoveryStatus::Trained && result.edid.modeCount == 1 && !result.edid.extensionCount);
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
                                        : std::deque(fault == Fault::Defer ? 4u : 1u, fault);
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    const auto status = engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result);
    CHECK(result.training.attempts == 1 && f.statusFaults.empty());
    CHECK(f.dpcd[0x102] == 0 && f.regs[kState] == 0);
    if (fault == Fault::None) {
      CHECK(status == DpDiscoveryStatus::Trained && f.statusReads == 5);
      CHECK(engine.close());
    } else {
      CHECK(status == DpDiscoveryStatus::TrainError && result.training.status == DpTrainStatus::AuxError);
      CHECK(result.training.auxStatus == (fault == Fault::Nack ? DpAuxStatus::Nack : DpAuxStatus::Defer));
      CHECK(f.statusReads == (fault == Fault::Nack ? 1u : 4u) && !engine.sendVideo());
    }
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
    CHECK(result.capsRetries == 1 && capsReads(f) == 2 && f.capsDelays == 1 && f.capsFaults.empty());
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    // The AUX attempt bound of each read is unchanged: a timed-out read still spends its four attempts inside the window.
    Fake f;
    prepareEdid(f, 1);
    f.capsFaults = {Fault::Nack, Fault::Timeout, Fault::Nack};
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::Trained);
    CHECK(result.capsRetries == 2 && capsReads(f) == 4 && f.capsDelays == 2 && f.capsFaults.empty() && f.resets == 1);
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
    CHECK(capsReads(f) == kSinkCapsRetries + 1 && f.capsDelays == kSinkCapsRetries && f.capsFaults.empty());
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
    CHECK(capsReads(f) == 2 && f.capsDelays == 2 && f.capsFaults.size() == 1 && !engine.active());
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
  f.trainingStatus.resize(16); // Five more failed polls at each remaining four-lane rate.
  f.trainingStatus.push_back({0x11});
  f.trainingStatus.push_back({0x77, 0, 1});
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingHpd hpd;
  const auto plug = event(3, true);
  DpDiscovery result;
  CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::Trained);
  CHECK(result.training.attempts == 4 && result.training.link.lanes == 2 && result.training.link.rateKhz == 540000);
  CHECK(f.links == (std::vector<std::pair<uint32_t, unsigned>>{
    {540000000, 4}, {270000000, 4}, {162000000, 4}, {540000000, 2},
  }));
  CHECK(f.statusReads == 18 && f.trainingStatus.empty() && f.dpcd[0x103] == 0);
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
  CHECK(f.claimCount == 2 && f.unclaimCount == 1 && f.regs[kPhy + 0x1c] == 0x4c && f.dioSelect == 0x78);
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
  f.failDio = true;
  CHECK(run() == DpDiscoveryStatus::RouteError && !work.irq);
  CHECK(result.restorePending && engine.restorePending() && !engine.sendVideo() && f.claimed);
  f.failDio = false;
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
  CHECK(parseEdidPrefix(raw.data(), length, info) == EdidStatus::Ok && info.extensionCount == 1);
  CHECK(raw == f.edid && info.hasAudio());
  // Four short reads after an ACKed first chunk in segment 1. Each attempt
  // must send the segment and offset again and terminate the open transaction.
  f.faults.assign(18, Fault::None);
  for (unsigned i = 0; i < 4; ++i)
    f.faults.insert(f.faults.end(), {Fault::None, Fault::None, Fault::None, Fault::Short, Fault::None});
  const size_t first = f.requests.size();
  CHECK(engine.readEdid(raw.data(), raw.size(), length) == DpEdidRead::Ok && length == 272);
  CHECK(f.requests.size() == first + 38 && f.faults.empty() && !f.ddcOpen);
  CHECK(parseEdidPrefix(raw.data(), length, info) == EdidStatus::Ok && info.extensionCount == 1);
  CHECK(engine.close());
}

void testDockCancellation()
{
  for (unsigned cause : {0u, 1u, 2u, 3u}) {
    Fake f;
    prepareEdid(f, 2);
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    DpDiscovery result;
    SleepGate sleep;
    CHECK(sleep.beginWork());
    auto plug = event(3, true);
    DpTrainingTicket ticket{hpd, hpd.observe(plug)};
    ticket.armSleep(sleep);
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
      if (!cause) CHECK(sleep.suspend());
      else hpd.observe(event(3, cause == 1, cause == 2));
      uint32_t generation;
      CHECK(!engine.irqRetryPending() && engine.routeLost(generation));
      CHECK(engine.trainingEvent(1, plug, ticket, result, 101) == DpDiscoveryStatus::Ignored);
      CHECK(f.requests.size() == requests);
    }
    CHECK(engine.close() && !engine.irqRetryPending());
    sleep.releaseWork();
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
    CHECK(!f.claimAttempts && f.stores.empty() && !f.reads && f.dioStores.empty() && f.gets.empty());
  }
}

struct LiveConnector {
  static constexpr uint64_t now = 1000;
  UsbcDpObservation owner;
  DpConnector connector;
  uint32_t seq = 0, generation = 1;
  uint64_t request = 0, committed = 0;
  int gpio = 1;

  void publish(bool attached = true, bool valid = true, uint8_t partner = 2, bool newRequest = true)
  {
    if (newRequest) ++request;
    if (valid) committed = request;
    PianoUsbcObservation s{};
    s.version = PIANO_USBC_OBSERVATION_VERSION;
    s.owned = s.ready = 1;
    s.valid = valid;
    s.updated_ms = now;
    s.expires_ms = now + 100;
    s.generation = generation;
    s.seq = ++seq;
    s.ucsi_version = 0x110;
    s.connector = 1;
    s.status_bytes = 9;
    s.status[2] = attached ? 8 : 0;
    s.status[3] = partner << 5;
    owner.publish(s, request, committed);
  }
  void startStatus()
  {
    ++request;
    owner.publish(owner.get().ucsi, request, committed);
  }
  void pan(const PortEvent &e) { connector.ingest(e, owner.get(), now); }
  void poll() { connector.poll(owner.get(), now, gpio); }
};

LiveConnector *witness;
bool currentWitness(uint64_t epoch, uint8_t orientation)
{
  return epoch == witness->owner.get().epoch &&
         dpWitness(witness->owner.get(), LiveConnector::now, witness->gpio, orientation);
}

void testLiveConnector()
{
  const auto plug = event(3, true), unplug = event(3, true, false);
  const auto take = [](LiveConnector &c, PortEvent &e, DpTrainingTicket &ticket) {
    c.poll();
    return c.connector.take(e, ticket, currentWitness);
  };
  for (bool duringPll : {false, true}) {
    for (bool panEdge : {false, true}) {
      LiveConnector c;
      witness = &c;
      c.publish(false);
      c.pan(plug);
      PortEvent work;
      DpTrainingTicket old;
      CHECK(!take(c, work, old)); // A cached connected sample cannot witness a new route.
      c.publish();
      CHECK(take(c, work, old) && old.current() && activeDpRoute(work) == activeDpRoute(plug));

      Fake f;
      prepareEdid(f, 1);
      f.requireAdjust = true;
      f.unplug = panEdge ? unplug : PortEvent{};
      f.replug = [](Fake &fixture) {
        auto &c = *witness;
        if (fixture.unplug.valid) c.pan(fixture.unplug);
        else {
          ++c.generation;
          c.publish(false);
          c.publish(true); // Both UCSI edges can land before DP is scheduled.
        }
        c.pan(event(3, true));
        c.publish(true);
        fixture.requestsAtDrop = fixture.requests.size();
      };
      if (duringPll) f.dropDuringPllWait = true;
      else f.dropHpdAt = 2;
      DpComboPhy combo(f.ops());
      DpAuxEngine engine(2, combo);
      DpDiscovery result;
      CHECK(engine.trainingEvent(1, work, old, result) == DpDiscoveryStatus::HpdLost);
      CHECK(!old.current() && f.requestsAtDrop == f.requests.size() && !engine.sendVideo());
      checkUsbRestored(f, combo);

      DpTrainingTicket fresh;
      CHECK(take(c, work, fresh) && fresh.current() && fresh.generation != old.generation);
      CHECK(engine.trainingEvent(1, work, fresh, result) == DpDiscoveryStatus::Trained);
      c.publish(false); // A committed detach revokes even without PAN or a UCSI generation change.
      c.publish(true);
      CHECK(!fresh.current() && !engine.sendVideo());
      uint8_t resultByte = 0x55;
      const auto requests = f.requests.size();
      CHECK(engine.auxRead(0, &resultByte, 1) == DpAuxStatus::HpdLost &&
            requests == f.requests.size() && resultByte == 0x55);
      CHECK(take(c, work, fresh) && !activeDpRoute(work));
      CHECK(engine.trainingEvent(1, work, fresh, result) == DpDiscoveryStatus::Disconnected);
      CHECK(!take(c, work, fresh)); // An old PAN cannot latch onto the new connected sample.
      checkUsbRestored(f, combo);
    }
  }

  LiveConnector c;
  witness = &c;
  c.publish();
  c.pan(plug);
  c.publish();
  c.gpio = 0;
  PortEvent work;
  DpTrainingTicket ticket;
  CHECK(!take(c, work, ticket)); // GPIO must agree with the firmware orientation.
  c.gpio = 1;
  CHECK(!take(c, work, ticket));
  c.pan(plug);
  c.publish();
  CHECK(take(c, work, ticket) && ticket.current());
  auto s = c.owner.get();
  s.ucsi.ucsi_version = 0x200;
  s.ucsi.status_bytes = 11;
  CHECK(!dpWitness(s, LiveConnector::now, 1, 1)); // UCSI 2.x also reports orientation.
  s.ucsi.status[10] = 0x40;
  CHECK(dpWitness(s, LiveConnector::now, 1, 1));
  CHECK(!dpWitness(s, s.ucsi.expires_ms + 1, 1, 1));

  c.publish(true, true, 1); // Data role changed, even with the same owner generation.
  CHECK(!ticket.current() && take(c, work, ticket) && !activeDpRoute(work));
  c.pan(plug);
  c.publish(true, true, 1);
  CHECK(take(c, work, ticket) && ticket.current());
  c.owner.revoke(); // Transport loss.
  CHECK(!ticket.current() && take(c, work, ticket) && !activeDpRoute(work));

  c.publish();
  c.pan(plug);
  c.connector.poll(c.owner.get(), LiveConnector::now + DpConnector::kPendingPanMs + 1, c.gpio);
  CHECK(!c.connector.needsSample());

  LiveConnector pending;
  witness = &pending;
  pending.publish(false);
  pending.startStatus();
  pending.pan(plug);
  pending.publish(true, true, 2, false);
  CHECK(!take(pending, work, ticket));
  ++pending.generation;
  pending.publish(true, false, 2, false);
  CHECK(!take(pending, work, ticket));
  pending.publish();
  CHECK(!take(pending, work, ticket)); // the transport changed after the old status; its PAN was retired
  pending.pan(plug);
  pending.publish();
  CHECK(take(pending, work, ticket) && ticket.current());

  uint8_t pan[32]{0x0c, 0x80, 0, 0, 1, 0, 0, 0, 0x16, 0, 1, 0xff};
  pan[13] = 1;
  pan[14] = 2;
  pan[20] = 0x43;
  CHECK(activeDpRoute(decodeLivePortEvent(pan, sizeof pan)) == activeDpRoute(plug));
  // The real dock frames (2026-12-13) carry pmic_glink type 2 (PMIC_GLINK_NOTIFY): testDockCapture below.
  CHECK(decodeLivePortEvent(pianodock20261213::kPanAttach, 32).valid);
  pan[4] = 3;
  CHECK(!decodeLivePortEvent(pan, sizeof pan).valid);
  pan[4] = 1;
  UsbcDpPanGate gate;
  bool changed = false;
  const auto first = gate.receive(pan, sizeof pan, changed);
  CHECK(changed && gate.pending());
  pan[20] = 0x03;
  const auto low = gate.receive(pan, sizeof pan, changed);
  CHECK(changed && low != first);
  pan[20] = 0x43;
  const auto newest = gate.receive(pan, sizeof pan, changed);
  CHECK(changed && newest != low && gate.pending());
  gate.delivered(first);
  gate.delivered(low);
  CHECK(gate.pending());
  pan[20] |= 0x80;
  CHECK(gate.receive(pan, sizeof pan, changed) == newest && !changed);
  gate.delivered(newest);
  CHECK(!gate.pending());
  CHECK(gate.receive(pan, 21, changed) == newest && !changed);
  CHECK(decodeLivePortEvent(pan, 31).valid && !decodeLivePortEvent(pan, 20).valid);
  pan[4] = 0xff;
  CHECK(!decodeLivePortEvent(pan, sizeof pan).valid);
  pan[4] = 1;
  pan[14] = 3;
  CHECK(!activeDpRoute(decodeLivePortEvent(pan, sizeof pan)));
}

// The real dock session of 2026-12-13 (include/tests/PianoUsbcDockCapture.h) through PianoPower's PAN gate and the DP connector:
// pin D beside USB 3, plug normal (gpio61 low), partner "powered cable + UFP".
void testDockCapture()
{
  using namespace pianodock20261213;
  LiveConnector c;
  witness = &c;
  c.gpio = 0;
  c.publish(true, true, 4);
  UsbcDpPanGate gate;
  bool changed = true;
  PortEvent work;
  DpTrainingTicket ticket;
  const auto step = [&](const uint8_t *frame) {
    const auto sequence = gate.receive(frame, 32, changed);
    if (changed) c.owner.revoke();          // PianoPower::channelReceive
    c.pan(decodeLivePortEvent(frame, 32));  // PianoDp::portEvent
    gate.delivered(sequence);
    c.publish(true, true, 4);               // the status read that follows every PAN
    c.poll();
  };
  // PAN #1: alt mode entered, HPD low: decoded, no route yet.
  const PortEvent attach = decodeLivePortEvent(kPanAttach, sizeof kPanAttach);
  CHECK(attach.valid && attach.dp && attach.svid == 0xff01 && attach.vid == 0x2109 && attach.mux == kMuxUsb3Dp &&
        attach.orientation == 0 && attach.pin == 4 && !attach.hpd && !attach.irq && !activeDpRoute(attach));
  step(kPanAttach);
  CHECK(!changed && !gate.pending() && !c.connector.take(work, ticket, currentWitness));
  // The plan PianoDp logged for it: "DIO4485 enable 0xf8 select 0x18, QMP USB3 + DP (2 lanes), DP 2 lanes".
  PortState port;
  portStep(port, attach);
  const PlugPlan plan = plugPlan(port);
  CHECK(plan.drive && plan.dioEnable == 0xf8 && plan.dioSelect == 0x18 && plan.qmpMode == 3 && plan.lanes == 2 && plan.usb3);
  // PAN #2: HPD high: a route edge at the gate (the witness is fenced until the next status), then one admitted training event
  // whose ticket shares the USB 3 route.
  const PortEvent high = decodeLivePortEvent(kPanHpdHigh, sizeof kPanHpdHigh);
  CHECK(high.valid && high.hpd && high.pin == 4 && activeDpRoute(high) == ((4u << 1) | 0u) && pinInfo(high.pin).usb3 &&
        pinInfo(high.pin).lanes == 2);
  step(kPanHpdHigh);
  CHECK(changed && !gate.pending());
  CHECK(c.connector.take(work, ticket, currentWitness) && ticket.current() && activeDpRoute(work) == activeDpRoute(high));
  // The wrong plug side would not pass: gpio61 must agree with the PAN's orientation.
  CHECK(dpWitness(c.owner.get(), LiveConnector::now, 0, work.orientation) &&
        !dpWitness(c.owner.get(), LiveConnector::now, 1, work.orientation));
  // PAN #3: detach (mux 0): a route edge again; the admitted route is retired with a closing event.
  const PortEvent gone = decodeLivePortEvent(kPanDetach, sizeof kPanDetach);
  CHECK(gone.valid && gone.mux == kMuxNone && !gone.hpd && !activeDpRoute(gone));
  step(kPanDetach);
  CHECK(changed && !ticket.current());
  CHECK(c.connector.take(work, ticket, currentWitness) && !activeDpRoute(work) && !c.connector.needsSample());
  // A header type that is neither 1 nor 2 moves nothing.
  uint8_t other[32];
  std::copy(kPanHpdHigh, kPanHpdHigh + 32, other);
  other[4] = 3;
  UsbcDpPanGate fresh;
  fresh.receive(other, 32, changed);
  CHECK(!changed && !decodeLivePortEvent(other, 32).valid);
}

struct StreamFixture {
  static constexpr uint32_t cb = 0x24000;
  static constexpr uint16_t asid = 7;
  using Result = pianodpd::Result;
  using Backend = pianodpu::dp::Backend;
  using Scanout = pianodpu::dp::Scanout;

  DpAuxEngine &aux;
  StreamSession session;
  Scanout scanout;
  gopdp::HeadState display;
  std::map<uint32_t, uint32_t> regs;
  std::vector<char> order;
  std::vector<uint64_t> primaryPtes = std::vector<uint64_t>(pianodpu::smmu::kTableBytes / 8);
  std::vector<uint64_t> dpPtes = std::vector<uint64_t>(pianodpu::dp::kDmaTableBytes / 8);
  std::vector<uint64_t> primarySnapshot;
  pianodpu::smmu::BankPlan bank;
  pianodpu::dp::DmaArena arena;
  unsigned tlbiCount = 0, synced = 0;
  unsigned framePages = 0, stride = 0, frameBytes = 0;
  // With the cursor plane on (the daily line) its pipe is reserved: the lease stages DMA5 (kPipes 9) instead of DMA4.
  uint32_t reservedFetch = 0, firstPipe = 8;
  bool yieldCursor = false;
  bool mapped = false, stream = false, halted = false, holdDrain = false, detachOnLatch = false;
  bool mdssOn = true, mdpClock = true, vbifClock = true;
  unsigned gated = 0;
  unsigned flips = 0;
  static constexpr uint32_t intf = 0x34000, flush = 0x16018;

  StreamFixture(DpAuxEngine &engine, bool flip) : aux(engine)
  {
    using namespace pianodpu;
    bank.stage = flip ? smmu::Stage::s2 : smmu::Stage::s1;
    bank.cb = cb;
    bank.bank = asid;   // the bank's number is its ASID (PianoSmmuLeaf.h)
    smmu::Tables primary{primaryPtes.data(), testram::kWindowStretch + 0x100000, bank.stage};
    const auto noClean = [](const void *, size_t) {};
    smmu::buildTables(primary, noClean);
    const uint64_t pages[] = {testram::kRegion1Page};
    const char *why = nullptr;
    for (unsigned slot = 0; slot < smmu::kSlots; ++slot)
      CHECK(smmu::mapSlot(primary, slot, pages, 1, testram::kRegion0Page, noClean, &why));
    CHECK(arena.reserve(primary, dpPtes.data(), testram::kTopPage, noClean));
    primarySnapshot = primaryPtes;
    regs = {
      {kCtlBase + kCtlIntfActive, 6}, {kCtlBase + kCtlIntfMaster, 2},
      {kCtlBase + kCtlLayerActive, 3}, {kCtlBase + kCtlFetchActive, 3u << 16},
      {kCtlBase + kCtlPipeActive, 3u << 16},
      {kIntfBase + kIntfStride + kIntfEn, 1}, {kIntfBase + 2 * kIntfStride + kIntfEn, 1},
      {kIntfBase + kIntfStride + kIntfStatus, 1}, {kIntfBase + 2 * kIntfStride + kIntfStatus, 1},
      {kIntfBase + 2 * kIntfStride + kIntfMux, 1},
      {kPipes[0].base + kSrc0Addr, 0xfc800000}, {kDsppBase + kPcc, 1}, {kTopIntrEn, 0x08000000},
      // LM4 as an unused mixer is found: nothing staged anywhere, arbitrary words in the blend op, the constant alpha and the op mode.
      {kLmBase + 4 * kLmStride + kLmBgSrcSel, 0xc0c0}, {kLmBase + 4 * kLmStride + lmStage(0) + kLmFgSrcSel, 0xc0c0},
      {kLmBase + 4 * kLmStride + lmStage(0) + kLmBlendOp, 0x250}, {kLmBase + 4 * kLmStride + lmStage(0) + kLmConstAlpha, 0x01ff0000},
      {kLmBase + 4 * kLmStride + kLmOpMode, 0x3},
    };
    aux.beforeClose([](void *p) {
      auto &f = *static_cast<StreamFixture *>(p);
      const auto old = f.session.generation();
      if (!old) return true;
      f.session.revoke();
      if (f.scanout.disconnect(old) != Result::ok) return false;
      f.session.drained();
      CHECK(f.primaryPtes == f.primarySnapshot && !f.arena.owns(0) && !f.arena.owns(1));
      f.order.push_back('L'); // link may now be stopped
      return true;
    }, this);
  }

  void clean(const void *p, size_t bytes)
  {
    using namespace pianodpu::dp;
    const auto *pte = static_cast<const uint64_t *>(p);
    const auto base = synced % kSlotCount * kSlotPages;
    CHECK(pte == dpPtes.data() + base + 1 && bytes == framePages * sizeof(*pte));
    CHECK(dpPtes[base] == 0 && dpPtes[base + framePages + 1] == 0 && dpPtes[base + kSlotPages - 1] == 0);
    CHECK(primaryPtes == primarySnapshot);
    CHECK(bool(dpPtes[base + 1]) == !halted);
  }
  void wr64(uint32_t reg, uint64_t operand)
  {
    using namespace pianodpu;
    const bool stage1 = bank.stage == smmu::Stage::s1;
    CHECK(reg == cb + (stage1 ? smmu::kTlbival : smmu::kTlbiipas2l));
    const unsigned slot = synced % dp::kSlotCount;
    CHECK(operand == ((stage1 ? uint64_t(asid) << 48 : 0) | ((dp::slotIova(slot) >> 12) + tlbiCount)));
    ++tlbiCount;
  }
  void barrier() { CHECK(tlbiCount == framePages); }
  void wr(uint32_t reg, uint32_t value)
  {
    CHECK(reg == cb + pianodpu::smmu::kTlbSync && value == UINT32_MAX && tlbiCount == framePages);
    tlbiCount = 0;
    ++synced;
  }
  uint32_t rd(uint32_t reg) { CHECK(reg == cb + pianodpu::smmu::kTlbStatus); return 0; }
  void delayUs(unsigned) { CHECK(false); }

  bool mdpReady() const { return mdssOn && mdpClock; }
  uint32_t readMdp(uint32_t reg) { CHECK(mdpReady()); return regs[reg]; }
  void writeMdp(uint32_t reg, uint32_t value) { CHECK(mdpReady()); regs[reg] = value; }

  Backend backend()
  {
    using namespace pianodpu;
    using namespace pianodpu::dp;
    static constexpr auto get = [](void *p) -> StreamFixture & { return *static_cast<StreamFixture *>(p); };
    return {
      this,
      [](void *p, uint64_t gen) { return get(p).session.current(gen); },
      [](void *p, const Connection &, Occupancy &, Budget &b) {
        b = {5109350400, 4257792000, 575000000, 18900000000, 28500000000, 575000000};
        b.reservedFetch = get(p).reservedFetch;
        b.yieldablePanelFetch = get(p).yieldCursor ? overlay::kCursorFetch : 0;
        return true;
      },
      [](void *p, uint32_t reg, uint32_t &out) {
        auto &f = get(p);
        if (!f.mdpReady()) { ++f.gated; return false; }
        out = f.readMdp(reg);
        return true;
      },
      [](void *p, uint32_t reg, uint32_t value) {
        auto &f = get(p);
        const bool external = (reg >= 0x16000 && reg < 0x17000) ||
                              (reg >= intf && reg < intf + 0x1000) ||
                              (reg >= 0x48000 && reg < 0x4a000) ||
                              (reg >= kPipes[8].base && reg < kPipes[9].base + 0x400) ||
                              (reg >= 0x50000 && reg <= 0x50004);
        CHECK(external && f.stream);
        if (reg == 0x16000 + kCtlSwReset || (reg == intf + kIntfEn && !value))
          CHECK(f.halted && f.mapped);
        if (!f.mdpReady()) { ++f.gated; return false; }
        f.writeMdp(reg, value);
        return true;
      },
      [](void *) {},
      [](void *p, unsigned) {
        auto &f = get(p);
        if (!f.mdpReady()) return;
        f.regs[intf + kIntfStatus] = f.regs[intf + kIntfEn];
        if (f.regs[intf + kIntfStatus]) ++f.regs[intf + kIntfFrameCount];
        f.regs[flush] = 0;
        f.regs[0x16000 + kCtlSwReset] = 0;
        if (f.detachOnLatch) {
          f.detachOnLatch = false;
          witness->pan(event(3, true, false));
          witness->publish(false);
        }
      },
      [](void *p, uint64_t generation, const Plan &plan) {
        auto &f = get(p);
        CHECK(f.order.empty() || f.order.back() == 'L');
        CHECK(plan.vote.dpPixelHz && plan.stream.nvid == 0x8000);
        if (f.yieldCursor) {
          CHECK(plan.path.count == 2 && plan.path.pipeMask() == ((1u << 8) | (1u << 9)));
          CHECK(plan.vote.minimumMdpHz == 575000000 && plan.vote.dpPixelHz == 297000000);
          CHECK(f.regs[kCtlBase + kCtlFetchActive] & overlay::kCursorFetch);
          f.regs[kCtlBase + kCtlFetchActive] &= ~overlay::kCursorFetch;
          f.regs[kCtlBase + kCtlPipeActive] &= ~overlay::kCursorFetch;
        }
        f.order.push_back('P');
        f.mapped = f.stream = true;
        f.halted = false;
        f.stride = (plan.width * 4 + 63u) & ~63u;
        f.frameBytes = f.stride * plan.height;
        f.framePages = (f.frameBytes + 4095) / 4096;
        std::vector<uint64_t> pages(f.framePages);
        for (unsigned slot = 0; slot < kSlotCount; ++slot) {
          for (unsigned i = 0; i < f.framePages; ++i)
            pages[i] = testram::kWindowStretch + (generation * 2 + slot) * 0x2000000 + i * 4096;
          CHECK(f.arena.map(slot, pages.data(), f.framePages, f.bank, f));
        }
        return Result::ok;
      },
      [](void *p, uint64_t, unsigned slot, Frame &frame) {
        CHECK(get(p).mapped && slot < kSlotCount && get(p).arena.owns(slot));
        frame = {get(p).stride, get(p).frameBytes};
        return true;
      },
      [](void *p, uint64_t) {
        CHECK(get(p).mapped && get(p).regs[intf + kIntfEn] == 1);
        get(p).order.push_back('V');
        return get(p).aux.sendVideo();
      },
      [](void *p, uint64_t) {
        CHECK(get(p).mapped && get(p).halted && get(p).regs[intf + kIntfEn] == 1);
        if (!get(p).aux.quiesceVideo()) return false;
        get(p).order.push_back('I');
        return true;
      },
      [](void *p, uint64_t) {
        auto &f = get(p);
        if (f.holdDrain || !f.mdpReady() || !f.vbifClock) { ++f.gated; return false; }
        CHECK(f.readMdp(intf + kIntfStatus) && f.readMdp(intf + kIntfEn));
        f.halted = true;
        f.order.push_back('R');
        return true;
      },
      [](void *p, uint64_t, bool wasStaged) {
        auto &f = get(p);
        CHECK(wasStaged && f.mapped && f.halted && f.stream);
        if (!f.mdpReady() || !f.vbifClock) { ++f.gated; return false; }
        CHECK(!f.readMdp(intf + kIntfStatus) && !f.readMdp(0x16000 + kCtlIntfActive));
        CHECK(f.arena.retire(f.halted, f.bank, f));
        f.mapped = false;
        f.stream = false;
        f.order.push_back('C');
        return true;
      },
    };
  }

  // While the lease is up, each DP pipe carries the words the live DMA4 cursor and the reference use (op-mode override, format,
  // unpack, a zero pixel extension whose window is the source size), and sits on its mixer's first numbered stage under the opaque
  // blend: the base stage and the stages above it blend nothing. The mixers' other op-mode bits are the ones they were found with.
  void checkStagedPipe(unsigned count, uint32_t width, uint32_t height)
  {
    using namespace pianodpu;
    constexpr uint32_t foundOpMode = 0x3;   // what the unused mixers were found with (above)
    const uint32_t w = width / count, size = height << 16 | w;
    CHECK(regs.count(kPipes[8].base + kSrcFormat) == (firstPipe == 8) && regs.count(kPipes[9].base + kSrcFormat) == (firstPipe == 9 || count == 2));
    for (unsigned i = 0; i < count; ++i) {
      const uint32_t s = kPipes[firstPipe + i].base, m = kLmBase + (4 + i) * kLmStride;
      CHECK(regs.at(s + kOpMode) == dp::kPipeOpMode && regs.at(s + kSrcFormat) == dp::kPipeFormat &&
            regs.at(s + kUnpack) == dp::kPipeUnpack && regs.at(s + kMultirect) == 0);
      CHECK(regs.at(s + kSrcSize) == size && regs.at(s + kOutSize) == size && regs.at(s + kSrcXy) == i * w && regs.at(s + kOutXy) == 0);
      for (uint32_t ext : dp::kPipePixelExt)
        CHECK(regs.at(s + ext) == 0 && regs.at(s + ext + 4) == 0 && regs.at(s + ext + 8) == size);
      CHECK(regs.at(m + kLmBgSrcSel) == 0xc0c0 && regs.at(m + kLmOutSize) == size);
      CHECK(regs.at(m + lmStage(0) + kLmFgSrcSel) == (0xc000u | kPipes[firstPipe + i].id) &&
            regs.at(m + lmStage(0) + kLmBlendOp) == dp::kPipeStageBlend && regs.at(m + lmStage(0) + kLmConstAlpha) == dp::kPipeStageAlpha);
      for (unsigned stage = 1; stage < kLmStages; ++stage) CHECK(regs.at(m + lmStage(stage) + kLmFgSrcSel) == 0xc0c0);
      CHECK(regs.at(m + kLmOpMode) == (i ? 0x80000000u : foundOpMode));
    }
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
  CHECK(!streamRequested(0) && streamRequested(1) && streamRequested(2) && !streamRequested(3));
  CHECK(streamProfile(boot) == Stream::desktop);
  args[kStreamArg] = 1;
  CHECK(streamProfile(boot) == Stream::pattern);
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

  for (const auto profile : {Stream::pattern, Stream::desktop}) {
    for (bool flip : {false, true}) {
      const bool wide = profile == Stream::desktop && flip;
      LiveConnector connector;
      connector.gpio = flip;
      witness = &connector;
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
      StreamFixture f(aux, flip);
      // A narrow DP stream can stay on DMA5. 4K60 takes DMA4 after the primary yields it.
      f.yieldCursor = wide;
      f.reservedFetch = flip && !wide ? pianodpu::overlay::kCursorFetch : 0;
      f.firstPipe = f.reservedFetch ? 9 : 8;
      const auto panel = f.regs;
      uint64_t previous = 0;
      for (unsigned cycle = 0; cycle < 16; ++cycle) {
        PortEvent work;
        DpTrainingTicket ticket;
        DpDiscovery result;
        connector.publish();
        connector.pan(event(3, flip));
        connector.publish();
        connector.poll();
        CHECK(connector.connector.take(work, ticket, currentWitness));
        CHECK(aux.trainingEvent(1, work, ticket, result) == DpDiscoveryStatus::Trained);
        const auto modes = buildDpExternalModes(result.edid, result.training.link, DpPixelFormat::Rgb8);
        CHECK(modes.count == 1);
        const auto &mode = modes.modes[0];
        if (wide) {
          CHECK(mode.horizontal.active == 3840 && mode.vertical.active == 2160 && mode.refresh16_16 == (60u << 16));
          f.regs[pianodpu::kCtlBase + pianodpu::kCtlFetchActive] |= pianodpu::overlay::kCursorFetch;
          f.regs[pianodpu::kCtlBase + pianodpu::kCtlPipeActive] |= pianodpu::overlay::kCursorFetch;
        } else {
          CHECK(mode == kTest1080p60);
        }
        const auto sink = displaySink(result.edid);
        CHECK(sink.manufacturer == 0x5274 && sink.product == 0x1234 && sink.serial == 0x5678 &&
              sink.week == 19 && sink.year == 2022 && sink.widthMm == 600 && sink.heightMm == 340);
        CHECK(std::string_view(sink.name.text) == "DP Sink");
        CHECK(!f.scanout.head().generation);
        f.session.begin(ticket);
        const auto generation = f.session.generation();
        CHECK(generation > previous);
        CHECK(f.scanout.connect(generation, {sink, mode, result.training.link}, f.backend()) == Result::ok);
        f.checkStagedPipe(wide ? 2 : 1, mode.horizontal.active, mode.vertical.active);
        if (profile == Stream::desktop) {
          CHECK(f.display.observe(f.scanout.head()).plug);
          CHECK(f.scanout.head().sink == sink && f.scanout.head().mode == mode);
          for (unsigned i = 0; i < 6; ++i) {
            const unsigned slot = (i + 1) % 2;
            CHECK(f.display.accepts(generation, slot));
            CHECK(f.scanout.present(generation, slot) == Result::ok);
            CHECK(f.display.observe(f.scanout.head()).vblank && f.scanout.head().frontSlot == slot);
            CHECK(!f.display.accepts(generation, slot) && !f.display.accepts(previous, slot ^ 1));
            ++f.flips;
          }
        } else {
          CHECK(f.scanout.head().frontSlot == 0);
        }
        f.holdDrain = true;
        if (cycle == 1 && profile == Stream::desktop && flip) {
          f.detachOnLatch = true;
          CHECK(f.scanout.present(generation, 1) == Result::held);
        } else {
          connector.pan(event(3, flip, false));
          connector.publish(false);
        }
        CHECK(!f.scanout.head().generation);
        if (profile == Stream::desktop) CHECK(f.display.observe(f.scanout.head()).unplug);
        CHECK(!aux.close() && aux.restorePending() && f.mapped && f.stream);
        CHECK(f.regs[StreamFixture::intf + pianodpu::kIntfEn] == 1);
        CHECK(f.scanout.connect(generation + 1, {sink, modes.modes[0], result.training.link}, f.backend()) == Result::busy);
        f.holdDrain = false;
        if (!cycle) {
          link.holdMainlink = true;
          CHECK(!aux.close() && f.mapped && f.halted && f.stream && link.claimed);
          CHECK(f.regs[StreamFixture::intf + pianodpu::kIntfEn] == 1);
          link.holdMainlink = false;
        }
        CHECK(aux.close() && !f.mapped && !f.stream && !f.scanout.ownsLease());
        const auto n = f.order.size();
        CHECK(n >= 6 && f.order[n - 4] == 'R' && f.order[n - 3] == 'I' && f.order[n - 2] == 'C' && f.order[n - 1] == 'L');
        for (auto [reg, value] : panel) CHECK(f.regs[reg] == value);
        CHECK(f.scanout.present(generation, 1) == Result::offline);
        checkUsbRestored(link, combo);
        previous = generation;
      }
      CHECK(f.flips == (profile == Stream::desktop ? 96 : 0));
      CHECK(f.synced == 16 * 4 && std::all_of(f.dpPtes.begin(), f.dpPtes.end(), [](uint64_t pte) { return pte == 0; }));
    }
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
  CHECK(charge.wrote(PIANO_CHG_FCC, 3200) && charge.icl < 1600);
  charge.hwAicl = 1;
  charge.ticks(4);
  CHECK(charge.icl == 1600 && charge.fcc == 3200);
  for (auto &gauge : charge.packs) gauge.tempDeciC = 460;
  charge.ticks(6);
  CHECK(charge.bus == 5000 && charge.icl <= 1600 && charge.fcc < 3200);
  for (auto &gauge : charge.packs) gauge.tempDeciC = 300;
  CHECK(charge.untilOn(30));
  for (auto &gauge : charge.packs) gauge.socPct = 80;
  charge.ticks(5);
  CHECK(charge.bus == 5000 && charge.enable == 0 && charge.link.st.hold);
  for (auto &gauge : charge.packs) gauge.socPct = 75;
  CHECK(charge.untilOn(30) && charge.enable == 1);
  setCable(charge, false);
  CHECK(!charge.contract.valid && !charge.link.st.attached);
  CHECK(!piano_charge_config_transaction(&charge.link.cfg, 1, 80, 75, 2, 0));
  charge.link.syncPpsOption(charge.m);
  const size_t ppsStart = charge.writes.size();
  setCable(charge, true, ppsBank());
  CHECK(charge.untilOn() && charge.contract.protocol == PIANO_CONTRACT_PPS && charge.bus == 9000);
  CHECK(charge.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 2500), ppsStart));
  setCable(charge, false);
  const unsigned raises = charge.raises;
  setCable(charge, true, qc(PIANO_CHG_T_SDP));
  charge.ticks(5);
  CHECK(charge.bus == 5000 && charge.raises == raises && !charge.link.st.volt_want_prop);
}

struct PortBench {
  inline static PortBench *live;
  PianoUsbComboLease lease;
  pianousbhost::QmpLoanLease usb;
  pianousbhost::test::QmpModel usbPhy;
  pianousbhost::test::Hal usbMmio{usbPhy};
  pianousbhost::QmpUpResult usbSession;
  pianousbhost::ControllerLoan loan;
  SleepGate sleep;
  DpConnector connector;
  UsbcDpObservation published;
  Fake wire;
  DpComboPhy combo{wire.ops()};
  DpAuxEngine aux{2, combo};
  StreamFixture display;
  Bench charging;
  const bool flip;
  uint64_t requested = 0;
  DpDiscovery discovery;
  DpTrainingTicket ticket;
  DpExternalTiming timing{};

  PortBench(bool reversed, unsigned panelHz)
      : display(aux, reversed), charging(pianopower::test::fixedOnly(), stockBuck()), flip(reversed)
  {
    using namespace pianodpu;
    wire.boardLease = &lease;
    prepareEdid(wire, 2);
    // A CTA-only monitor with a vendor-specific/empty manufacturer word.
    // 97 = UHD60, 95 = UHD30, 16 = FHD60.
    std::fill_n(wire.edid.begin() + 54, 18, 0);
    wire.edid[8] = wire.edid[9] = 0;
    const uint8_t cta[] = {2, 3, 8, 0, 0x43, 97, 95, 16};
    std::copy(std::begin(cta), std::end(cta), wire.edid.begin() + 128);
    sealEdid(wire.edid.data());
    sealEdid(wire.edid.data() + 128);
    for (unsigned i : {1u, 2u}) display.regs[kIntfBase + kIntfStride * i + kIntfVsyncPeriod] = panelHz == 120 ? 11760000 : 9800000;
  }

  PianoUsbcObservation sample()
  {
    auto sample = piano_usbc_observe(&charging.contract, true, true, charging.now);
    sample.host_flags |= PIANO_USBC_HOST_BOARD_ACKED | PIANO_USBC_HOST_OWN_BUS_GUARD;
    return sample;
  }

  void publishStatus()
  {
    charging.observe();
    ++requested;
    published.publish(sample(), requested, requested);
    connector.poll(published.get(), charging.now, flip);
  }

  void startUsb3()
  {
    CHECK(usb.claimUsb3(lease, flip));
    usbSession = pianousbhost::qmpUp(usbMmio, flip);
    CHECK(usbSession.ok && usbPhy.pipe && usbPhy.started);
  }

  void finishUsb3()
  {
    CHECK(lease.retireUsb3(flip) && pianousbhost::qmpDown(usbMmio, &usbSession).ok);
    CHECK(!usbPhy.started && !usbPhy.phyGdsc && !usbPhy.aux && !usbPhy.comAux && !usbPhy.ref && !usbPhy.pipe);
    CHECK(usb.releaseUsb3(lease));
  }

  static bool current(uint64_t epoch, uint8_t orientation)
  {
    return epoch == live->published.get().epoch &&
           dpWitness(live->published.get(), live->charging.now, live->flip, orientation);
  }

  DpDiscoveryStatus pan(PortEvent event, bool newPan = true)
  {
    live = this;
    if (newPan) connector.ingest(event, published.get(), charging.now);
    publishStatus();
    if (newPan && !connector.take(event, ticket, current)) return DpDiscoveryStatus::Ignored;
    if (activeDpRoute(event)) {
      CHECK(sleep.beginWork());
      ticket.armSleep(sleep);
      ticket.usb3 = pinInfo(event.pin).usb3 ? &lease : nullptr;
    }
    const auto status = aux.trainingEvent(1, event, ticket, discovery, charging.now);
    if (!aux.active() && !display.session.generation()) sleep.releaseWork();
    return status;
  }

  pianodpd::Result connectAttempt(uint32_t expectedHz, bool providerReady = true)
  {
    using pianodpd::Result;
    const auto &link = discovery.training.link;
    const auto modes = buildDpExternalModes(discovery.edid, link, DpPixelFormat::Rgb8);
    CHECK(modes.count && modes.modes[0].pixelHz == expectedHz);
    timing = modes.modes[0];
    if (!providerReady) return Result::busy;
    display.session.begin(ticket);
    const auto gen = display.session.generation();
    const auto result = display.scanout.connect(gen, {displaySink(discovery.edid), timing, link}, display.backend());
    if (result == Result::ok) CHECK(display.scanout.head().generation == gen);
    else if (!display.scanout.ownsLease()) {
      display.session.revoke();
      display.session.drained();
    }
    return result;
  }

  void connect(uint32_t expectedHz) { CHECK(connectAttempt(expectedHz) == pianodpd::Result::ok); }

  void retire()
  {
    CHECK(aux.close() && !display.scanout.ownsLease() && !display.session.generation());
    sleep.releaseWork();
    checkUsbRestored(wire, combo);
  }
};

void directDp(unsigned pin, bool flip, unsigned panelHz)
{
  PortBench port(flip, panelHz);
  const auto panel = port.display.regs;
  const auto up = event(pin, flip);
  const auto status = port.pan(up);
  if (status != DpDiscoveryStatus::Trained)
    std::fprintf(stderr, "direct pin=%u flip=%u: result=%u attempts=%u link=%u, UCSI %u/%u status=%u len=%u request=%llu epoch=%llu\n",
                 pin, flip, unsigned(status), port.wire.claimAttempts, port.discovery.training.link.rateKhz,
                 port.sample().ready, port.sample().valid, unsigned(port.sample().status[2]), unsigned(port.sample().status_bytes),
                 (unsigned long long)port.requested, (unsigned long long)port.published.get().epoch);
  CHECK(status == DpDiscoveryStatus::Trained && port.discovery.training.link.lanes == 4);
  CHECK(port.discovery.caps.maxRateKhz == kDpHbr3Khz && port.discovery.training.link.rateKhz == kDpHbr2Khz);
  port.connect(594000000);
  auto irq = up;
  irq.irq = true;
  port.wire.dpcd[0x202] = port.wire.dpcd[0x203] = port.wire.dpcd[0x204] = 0;
  port.wire.trainingStatus.assign(5, {}); // Fail HBR2 clock recovery, then accept HBR at four lanes.
  port.wire.holdIdle = true;
  CHECK(port.pan(irq) == DpDiscoveryStatus::Ignored && port.display.scanout.ownsLease());
  port.charging.now += 200;
  CHECK(port.pan(irq) == DpDiscoveryStatus::Trained && port.discovery.training.link.rateKhz == kDpHbrKhz);
  CHECK(port.discovery.training.attempts == 2 && !port.display.scanout.ownsLease());
  port.connect(297000000);
  CHECK(port.pan(event(pin, flip, false)) == DpDiscoveryStatus::Disconnected && port.sleep.mayFreeze());

  for (auto fault : {Fault::Nack, Fault::NoIrq}) {
    port.wire.statusFaults.assign(4, fault);
    CHECK(port.pan(up) == DpDiscoveryStatus::TrainError && port.sleep.mayFreeze() && !port.aux.active());
    CHECK(!port.sleep.suspend() && !port.sleep.takeAck());
    port.sleep.resume();
    CHECK(port.pan(event(pin, flip, false)) == DpDiscoveryStatus::Ignored);
  }
  CHECK(!port.lease.word() && !port.display.scanout.ownsLease());
  for (auto [reg, value] : panel) CHECK(port.display.regs[reg] == value);
}

void hubSequence(unsigned pin, bool flip, bool unplugMonitorFirst)
{
  using namespace pianousbhost;
  PortBench port(flip, 120);
  const auto panel = port.display.regs;
  port.charging.hub = true;
  CHECK(port.charging.untilOn() && port.charging.bus == 9000);
  PortWitnesses witnesses;
  witnesses.gpioRead = true;
  witnesses.gpioHigh = flip;
  witnesses.panSeen = true;
  witnesses.pan = {.ok = true, .full = true, .orientation = uint8_t(flip), .mux = pianoucsi::kMuxUsb3Dp};
  CHECK(observePort(witnesses, port.sample(), port.charging.now));
  const auto view = portView(witnesses);
  CHECK(view.vbus == 0 && !hostGate(true, view, false) && hostGate(true, view, true));
  CHECK(port.loan.begin(port.charging.now, 60000, false));
  port.startUsb3();
  const auto up = event(pin, flip);
  CHECK(port.pan(up) == DpDiscoveryStatus::Ignored && !port.aux.active());
  CHECK(port.lease.publishUsb3(flip));
  port.loan.started();
  CHECK(port.pan(up, false) == DpDiscoveryStatus::Trained && port.discovery.training.link.lanes == 2);
  port.connect(297000000);
  const size_t ssStores = port.usbPhy.stores.size();
  CHECK(port.loan.phase == LoanPhase::host && port.charging.bus == 9000);
  CHECK(port.charging.icl == 1600 && port.charging.fcc == 3200);

  if (unplugMonitorFirst) {
    CHECK(port.pan(event(pin, flip, false)) == DpDiscoveryStatus::Disconnected);
    CHECK(port.pan(up) == DpDiscoveryStatus::Trained);
    port.connect(297000000);
    CHECK(port.pan(event(pin, flip, false)) == DpDiscoveryStatus::Disconnected);
    CHECK(port.loan.phase == LoanPhase::host && (port.lease.word() & PianoUsbComboLease::kUsb3Mask));
    port.charging.ticks(2);
    CHECK(port.charging.bus == 9000 && port.charging.contract.valid);
  }
  CHECK(port.sleep.suspend() == !unplugMonitorFirst);
  CHECK(port.loan.end(port.charging.now, true, true, true, true, false, true, {}, LoanEnd::suspend) == LoanEnd::suspend);
  CHECK(port.loan.returning());
  CHECK(port.lease.retireUsb3(flip) == unplugMonitorFirst);
  port.charging.sleeping = true;
  port.charging.ticks(4);
  CHECK(port.charging.bus == 5000 && !port.charging.link.st.hold_awake);

  if (!unplugMonitorFirst) {
    // Faults outlast the first cancellation request. The worker still owns PM
    // completion and cannot release the link or USB clocks while VBIF is gated.
    CHECK(!port.sleep.takeAck(false));
    for (bool dropMdss : {false, true}) {
      port.display.mdssOn = !dropMdss;
      port.display.mdpClock = dropMdss;
      port.display.vbifClock = false;
      CHECK(!port.aux.close() && port.aux.restorePending() && port.display.mapped);
      CHECK(!port.lease.retireUsb3(flip) && !port.sleep.takeAck(false));
    }
    port.display.mdssOn = port.display.mdpClock = port.display.vbifClock = true;
    CHECK(port.display.gated >= 2);
  }
  if (!unplugMonitorFirst) {
    setCable(port.charging, false);
    port.published.revoke();
  }
  port.retire();
  CHECK(port.sleep.takeAck() == !unplugMonitorFirst && !port.sleep.takeAck());
  CHECK(port.usbPhy.started && port.usbPhy.stores.size() == ssStores);
  port.finishUsb3();
  port.loan.parked(true);
  if (unplugMonitorFirst) {
    port.usbPhy.glue = port.display.mdssOn = port.display.mdpClock = port.display.vbifClock = false;
    const auto usbStores = port.usbPhy.stores.size();
    const auto dpStores = port.wire.stores.size();
    setCable(port.charging, false);
    port.published.revoke();
    CHECK(port.sleep.blockLive() && port.usbPhy.stores.size() == usbStores && port.wire.stores.size() == dpStores);
    port.usbPhy.glue = port.display.mdssOn = port.display.mdpClock = port.display.vbifClock = true;
  }
  port.sleep.resume();
  port.charging.sleeping = false;
  ++port.charging.wakes;
  port.charging.tick();
  port.loan.returned(true, true, true);
  port.loan.disconnected();
  CHECK(port.loan.canBegin() && !port.lease.word() && !port.charging.contract.connected && port.sleep.mayFreeze());
  CHECK(port.pan(event(pin, flip, false)) == DpDiscoveryStatus::Ignored);
  for (auto [reg, value] : panel) CHECK(port.display.regs[reg] == value);
}

void hubPowerRoleSwap(bool flip)
{
  using namespace pianousbhost;
  using namespace pianopower::test;
  PortBench port(flip, 120);
  const auto up = event(4, flip);
  port.charging.hub = true;
  CHECK(port.charging.untilOn());
  port.startUsb3();
  CHECK(port.lease.publishUsb3(flip));
  CHECK(port.loan.begin(port.charging.now, 60000, false));
  port.loan.started();
  CHECK(port.pan(up) == DpDiscoveryStatus::Trained);
  port.connect(297000000);
  const auto old = port.published.get().epoch;

  // The dock remains attached, but becomes a sink while its external supply
  // is absent. A stale 9V charge contract must lose authority immediately.
  port.charging.port.sourceSeen = false;
  port.charging.port.sinkSeen = port.charging.provider = true;
  port.charging.bus = 5000;
  port.charging.tick();
  CHECK(port.charging.link.plan.own_bus && !port.charging.link.plan.charge && !port.charging.contract.valid);
  port.publishStatus();
  CHECK(port.published.get().epoch != old && !port.ticket.current());
  CHECK(port.loan.end(port.charging.now, true, true, false, true) == LoanEnd::role);
  CHECK(port.loan.returning() && !port.lease.retireUsb3(flip));
  port.retire();
  port.finishUsb3();
  port.loan.returned(true, true, true);
  port.loan.retryAdmission();
  CHECK(port.loan.canBegin());

  auto wall = fixedOnly();
  wall.fw[1][2] = wall.fixed9RdoMa = 3000;
  setCable(port.charging, true, wall, true);
  port.publishStatus();
  CHECK(port.charging.untilOn() && port.charging.bus == 9000);
  port.startUsb3();
  CHECK(port.lease.publishUsb3(flip));
  CHECK(port.loan.begin(port.charging.now, 60000, false));
  port.loan.started();
  CHECK(port.pan(up) == DpDiscoveryStatus::Trained);
  port.connect(297000000);
  CHECK(port.charging.contract.valid && port.charging.link.st.hv == PIANO_CHG_HV_ON);
  port.retire();
  port.finishUsb3();
}

void hubPdRamp(bool flip)
{
  using namespace pianopower::test;
  PortBench port(flip, 120);
  setCable(port.charging, true, qc(PIANO_CHG_T_DCP), true);
  port.startUsb3();
  CHECK(port.lease.publishUsb3(flip));
  CHECK(port.loan.begin(port.charging.now, 60000, false));
  port.loan.started();
  CHECK(port.pan(event(4, flip)) == DpDiscoveryStatus::Trained);
  port.connect(297000000);

  pianousbc::Arbiter arbiter;
  arbiter.ucsi(port.sample(), port.charging.now);
  uint8_t pan[32]{0x0c, 0x80, 0, 0, 1, 0, 0, 0, 0x16, 0, 1, 0xff};
  pan[13] = flip;
  pan[14] = 3;
  pan[20] = 0x44;
  CHECK(arbiter.pan(pan, sizeof pan, port.charging.now));
  const auto arbiterEpoch = arbiter.epoch();
  const auto dpEpoch = port.published.get().epoch;
  const auto scanout = port.display.session.generation();
  const auto chargingGeneration = port.charging.contract.generation;
  port.charging.ch = fixedOnly();
  for (unsigned i = 0; i < 8 && port.charging.link.st.hv != PIANO_CHG_HV_ON; ++i) {
    port.charging.tick();
    port.publishStatus();
    arbiter.ucsi(port.sample(), port.charging.now);
    CHECK(arbiter.epoch() == arbiterEpoch && arbiter.plan().pan && arbiter.plan().hpd);
    CHECK(port.published.get().epoch == dpEpoch && port.ticket.current());
    CHECK(port.display.scanout.head().generation == scanout && port.usbPhy.started);
  }
  CHECK(port.charging.contract.generation != chargingGeneration);
  CHECK(port.charging.bus == 9000 && port.charging.link.st.hv == PIANO_CHG_HV_ON);
  port.retire();
  port.finishUsb3();
}

void hotDp4(bool flip)
{
  PortBench port(flip, 120);
  port.charging.hub = true;
  CHECK(port.charging.untilOn());
  port.startUsb3();
  CHECK(port.lease.publishUsb3(flip));
  CHECK(port.pan(event(4, flip)) == DpDiscoveryStatus::Trained);
  port.connect(297000000);
  const auto four = event(5, flip);
  CHECK(port.pan(four) == DpDiscoveryStatus::RouteError && !port.display.scanout.ownsLease());
  port.finishUsb3();
  CHECK(port.usb.claimUsb2Host(port.lease));
  port.aux.forget();
  CHECK(port.pan(four, false) == DpDiscoveryStatus::Trained);
  port.connect(594000000);
  CHECK(port.usb.usb2 && port.charging.bus == 9000);
  port.retire();
  port.usb.releaseUsb2Host(port.lease);
  CHECK(!port.lease.word());
}

void earlyPlugAndSleepReplay()
{
  using namespace pianodpu;
  using pianodpd::Result;
  PortBench port(false, 144);
  const auto up = event(3, false);
  CHECK(port.pan(up) == DpDiscoveryStatus::Trained);
  const auto first = port.charging.now;
  while (port.charging.now - first < 65000) {
    CHECK(port.connectAttempt(594000000, false) == Result::busy && port.ticket.current());
    port.charging.now += 500;
    port.publishStatus();
  }
  port.display.regs[kCtlBase + kCtlIntfActive] = 4;
  port.display.regs[kCtlBase + kCtlIntfMaster] = 0;
  CHECK(port.connectAttempt(594000000) == Result::busy);
  CHECK(port.display.order.empty());
  port.display.regs[kCtlBase + kCtlIntfActive] = 6;
  port.display.regs[kCtlBase + kCtlIntfMaster] = 2;
  port.connect(594000000);
  const auto gen = port.display.session.generation();
  CHECK(port.sleep.suspend() && !port.sleep.takeAck(false));
  CHECK(port.sleep.takeAck(true));
  port.sleep.resume();
  CHECK(!port.ticket.current() && !port.sleep.takeAck());
  port.retire();
  port.aux.forget();
  CHECK(port.pan(up, false) == DpDiscoveryStatus::Trained);
  port.connect(594000000);
  CHECK(port.display.session.generation() > gen);
  port.retire();
}

void resumeAttached(bool hub)
{
  PortBench port(hub, 120);
  port.charging.hub = hub;
  if (hub) {
    CHECK(port.charging.untilOn());
    port.startUsb3();
    CHECK(port.lease.publishUsb3(hub));
  }
  const auto up = event(hub ? 4 : 3, hub);
  CHECK(port.pan(up) == DpDiscoveryStatus::Trained);
  port.connect(hub ? 297000000 : 594000000);
  const auto old = port.display.session.generation();
  const auto route = port.ticket;
  const auto epoch = port.published.get().epoch;

  DpResumeFence fence;
  CHECK(port.sleep.suspend() && fence.transition(1, port.requested));
  port.published.holdForSleep();
  CHECK(!port.ticket.current());
  if (hub) CHECK(!port.lease.retireUsb3(hub));
  port.retire();
  if (hub) port.finishUsb3();
  CHECK(port.sleep.takeAck() && !port.sleep.takeAck() && fence.blocks(port.requested + 1));
  CHECK(!port.sleep.beginWork());

  port.sleep.resume();
  CHECK(fence.transition(2, port.requested) && fence.blocks(port.requested));
  port.connector.poll(port.published.get(), port.charging.now, hub);
  PortEvent work;
  DpTrainingTicket pending;
  CHECK(!port.connector.take(work, pending, PortBench::current) && port.connector.needsSample());
  CHECK(fence.blocks(port.requested) && !fence.blocks(port.requested + 1));
  port.publishStatus();
  CHECK(port.published.get().epoch == epoch);
  if (hub) {
    port.startUsb3();
    CHECK(port.lease.publishUsb3(hub));
  }
  port.ticket = route;
  port.aux.forget();
  CHECK(port.pan(up, false) == DpDiscoveryStatus::Trained);
  port.connect(hub ? 297000000 : 594000000);
  CHECK(port.display.session.generation() > old);
  port.retire();
  if (hub) port.finishUsb3();
}

// A sleep while port 0's acknowledgement is in flight. The codec's port state is the observation's `ready`; without it the connector
// drops an admitted route, and only a replug would bring the display back.
void sleepKeepsPort()
{
  for (const bool forgotten : {false, true}) {
    PianoMca m;
    uint8_t out[PIANO_MCA_PAN_REQUEST_BYTES];
    uint8_t pan[32] = {0x0c, 0x80, 0, 0, 2, 0, 0, 0, 0x16, 0, 1, 0xff, 0, 0, 2};
    pan[20] = 0x43;
    piano_mca_init(&m, 0, 0);
    piano_mca_link(&m, 1);
    CHECK(piano_mca_receive(&m, pan, sizeof pan) == McaPanNotified && m.pan_seen);
    CHECK(piano_mca_pan_next(&m, out) && out[12] == PIANO_MCA_PAN_ACK);

    LiveConnector c;
    witness = &c;
    c.publish(false);
    c.pan(event(3, true));
    c.publish();
    c.poll();
    PortEvent work;
    DpTrainingTicket route;
    CHECK(c.connector.take(work, route, currentWitness) && route.current());
    const auto epoch = c.owner.get().epoch;

    if (forgotten) piano_mca_pan_cancel(&m);
    else piano_mca_pan_requeue(&m);
    auto asleep = c.owner.get().ucsi;
    asleep.ready = m.pan_seen;
    asleep.valid = 0;
    asleep.host_flags |= PIANO_USBC_DP_RESAMPLE;
    c.owner.publish(asleep, c.request, c.committed);
    c.poll();
    c.publish();
    c.poll();
    CHECK(c.connector.needsSample() == !forgotten && route.current() == !forgotten);
    CHECK((c.owner.get().epoch == epoch) == !forgotten);
    CHECK((piano_mca_pan_next(&m, out) != 0) == !forgotten);
  }
}

} // namespace

// S36p28b (pad1, 2026-12-13): the VIA dock (pin D, USB 3 + DP 2 lanes) on a QMP window that returns each byte in all four lanes.
// The full-word PD_CTL read-back refused the route ("D3: discovery 3 ... shared route restore pending") and the rollback's own
// PD_CTL read-back refused the restore, so the DP claim stayed on the lease word (0x15) after the dock was gone and the USB host's
// loan end was refused every pass. Replays the captured frames: attach, HPD high, USB retire while DP holds the route, the
// mux-0 detach, a charger on the empty port, and the dock again.
void testByteLaneDock()
{
  using namespace pianodock20261213;
  Fake f;
  f.byteLanes = true;
  f.regs[kQmp] = 0x01;   // USB 3 only, as the survey reads it (01010101)
  f.inherited[unsigned(DpResource::QmpDomain)] = 1;
  f.inherited[unsigned(DpResource::QmpClocks)] = 1;
  f.inherited[unsigned(DpResource::UsbGlue)] = 1;
  prepareEdid(f, 1);
  PianoUsbComboLease lease;
  CHECK(lease.claimUsb3(false) && lease.publishUsb3(false) && lease.word() == 1);   // the USB 3 loan's route (lease 0x11 -> 0x1)
  f.boardLease = &lease;
  CHECK(f.read(kQmp) == 0x01010101u && f.read(kPhy + 0x18) == 0x02020202u);
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingHpd hpd;
  const PortEvent attach = decodeLivePortEvent(kPanAttach, sizeof kPanAttach);
  const PortEvent high = decodeLivePortEvent(kPanHpdHigh, sizeof kPanHpdHigh);
  const PortEvent gone = decodeLivePortEvent(kPanDetach, sizeof kPanDetach);
  CHECK(attach.valid && high.valid && gone.valid && high.pin == 4 && pinInfo(high.pin).usb3 && !activeDpRoute(attach));
  DpDiscovery result;
  for (unsigned cycle = 0; cycle < 2; ++cycle) {
    hpd.observe(attach);
    DpTrainingTicket ticket{hpd, hpd.observe(high)};
    ticket.usb3 = &lease;   // PianoDp::trainLink: a pin with USB 3 shares the route
    CHECK(engine.trainingEvent(1, high, ticket, result) == DpDiscoveryStatus::Trained);
    CHECK(!result.restorePending && combo.failure() == nullptr && combo.mode() == DpComboMode::Usb3PlusDp2Lane);
    CHECK(lease.word() == 5 && f.read(kQmp) == 0x03030303u && f.dioEnable == 0xf8 && f.dioSelect == 0x18);
    CHECK(result.edid.modeCount == 1 && result.training.link.lanes == 2);
    if (cycle == 0) {
      // The USB host's loan ends first (its role/unplug pass): it marks the route changing and must wait for DP.
      CHECK(!lease.retireUsb3(false) && lease.word() == 0x15);
      uint32_t generation = 0;
      CHECK(engine.routeLost(generation));
      CHECK(engine.close() && !engine.restorePending() && combo.restoreFailure() == nullptr);
      CHECK(lease.word() == 0x11 && lease.retireUsb3(false));   // the loan end goes through on the next pass
      // Then the mux-0 PAN: nothing left to close.
      CHECK(engine.trainingEvent(1, gone, {hpd, hpd.observe(gone)}, result) == DpDiscoveryStatus::Ignored);
    } else {
      // The mux-0 PAN first: the route closes, the claim and the DP bit go.
      CHECK(engine.trainingEvent(1, gone, {hpd, hpd.observe(gone)}, result) == DpDiscoveryStatus::Disconnected);
      CHECK(!result.restorePending && combo.restoreFailure() == nullptr && lease.word() == 1 && lease.retireUsb3(false));
    }
    checkUsbRestored(f, combo);
    CHECK(f.read(kPhy + 0x18) == 0x02020202u && f.read(kQmp) == 0x01010101u);   // the full words a 32-bit compare would have seen
    CHECK(lease.releaseUsb3(false) && lease.word() == 0);
    // A charger on the empty port: no DP, no USB 3 route; the next dock's loan may claim the route again.
    CHECK(engine.trainingEvent(1, gone, {hpd, hpd.observe(gone)}, result) == DpDiscoveryStatus::Ignored && lease.word() == 0);
    CHECK(lease.claimUsb3(false) && lease.publishUsb3(false) && lease.word() == 1);
    engine.forget();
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
    CHECK(powerWrites(f, kDpSetPowerD0) == 3 * (kSinkCapsRetries + 1) && capsReads(f) == kSinkCapsRetries + 1);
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
  CHECK(result.training.link.lanes == 2 && result.training.link.rateKhz == kDpHbr2Khz);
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
          result.training.link.rateKhz == kDpHbr2Khz);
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
          result.training.link.rateKhz == kDpHbr2Khz && result.powerAfterRead);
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
    f.testResponseNacks = 23;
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
    CHECK(engine.trained() && f.regs[kState] == 0x80 && f.requests.size() == before + 1);
    const auto *failed = obs.find("irq_hpd: DPCD 0x200-0x207 read failed (aux Nack)");
    CHECK(failed && failed->find("action: retry") != std::string::npos);
    CHECK(engine.trainingEvent(1, irq, ticket, result, 100) == DpDiscoveryStatus::Ignored);
    CHECK(f.requests.size() == before + 2 && f.claimCount == claims && f.regs[kState] == 0x80);
    CHECK(!engine.irqRetryPending());
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
}

int main()
{
  pianodpu::testram::bind();
  testRoutes();
  testAux();
  testEdid();
  testFallback();
  testRollback();
  testDefaultOff();
  testPanRoute();
  sleepKeepsPort();
  testTrainingDiscovery();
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
  testObservationEdidModes();
  testObservationReadFailures();
  testIrqService();
  testObservationIrq();
  testLiveConnector();
  testDockCapture();
  testByteLaneDock();
  const unsigned before = checks;
  testStreamLifecycle();
  std::printf("Phase 2D end-to-end: %u checks, 64 generations, 192 desktop swaps, 0 failures\n", checks - before);
  const auto matrix = checks;
  chargerSwaps();
  for (bool flip : {false, true}) {
    for (unsigned pin : {3u, 5u})
      for (unsigned panelHz : {120u, 144u}) directDp(pin, flip, panelHz);
    for (unsigned pin : {4u, 6u})
      for (bool monitorFirst : {false, true}) hubSequence(pin, flip, monitorFirst);
    hubPowerRoleSwap(flip);
    hubPdRamp(flip);
    hotDp4(flip);
  }
  earlyPlugAndSleepReplay();
  resumeAttached(false);
  resumeAttached(true);
  std::printf("USB-C cable matrix: 26 sequences, %u checks, 0 failures\n", checks - matrix);
  std::printf("PianoDp AUX, combo PHY and live connector interlock host tests: %u checks, 0 failures\n", checks);
}
