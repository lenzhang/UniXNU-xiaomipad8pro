// SPDX-License-Identifier: GPL-2.0-or-later
// The USB-C port's analog switch, a DIO4485 on i2c@a8c000 (QUP1 SE3, address 0x42): what the SBU pair carries, set by the port's one
// owner. D+/D- stay on USB with every setting, so the high-speed pair of a dock and the debug cable never lose their data line.
// Portable (host test tests/dio4485_host.cpp).
//
// From this repository: the QUP bring-up, the bounded transfers, the journal and the order of the switch's writes are
// package/PianoDp/DpSm8750.cpp's (dioBus, dioCommand, stopDio, set, restore) and DpComboPhy.cpp's (route), moved here with the
// port's ownership; the GENI register and timing encodings there are from the qcom-geni-se and i2c-qcom-geni hardware reference.
// The owner's shape (one setting per pass, before the firmware is answered) follows
// https://github.com/yzddmr6/onepluspad-2pro-macos 85505357a899834d96e0d67b8fab71c2ac33dfdf, BSD-2-Clause-Patent, whose board has
// its switch in the PMIC instead.
//
// The Hal is XhciHost.h's (rd, wr, delayUs) plus gccLock()/gccUnlock(): the vote word GCC + 0x52008 is shared with other drivers, and
// each bit of it is counted (PianoGccBranches.h): PianoTouch takes the wrapper's clocks off in a system sleep, and never under a setting.
#pragma once
#include <stdint.h>
#include "UsbHostHw.h"
#include <PianoGccBranches.h>

namespace dio4485 {

enum class Aux : uint8_t { off, normal, reverse };

// SWITCH_ENABLE: the device (7), SBU to AUX (6:5), D+/D- to USB (4:3). SWITCH_SELECT: the USB pair (4:3), SBU crossed (6:5).
constexpr uint8_t kSbuBits = 0x60, kUsbOnly = 0x98, kSelectUsb = 0x18;
constexpr uint8_t enableOf(Aux aux) { return uint8_t(kUsbOnly | (aux == Aux::off ? 0 : kSbuBits)); }
constexpr uint8_t selectOf(Aux aux) { return uint8_t(kSelectUsb | (aux == Aux::reverse ? kSbuBits : 0)); }

// SM8750 GCC and pinctrl, QUP1 SE3.
constexpr uint64_t kGcc = pianohw::kGcc, kQup = 0x00a8c000, kQupBytes = 0x4000;
constexpr uint64_t kVote = kGcc + pianogcc::kBranchVote, kRcg = kGcc + 0x182a0, kMasterAhb = kGcc + 0x23140, kSlaveAhb = kGcc + 0x23144,
                   kBranch = kGcc + 0x18290;
constexpr uint32_t kVotes = pianogcc::kQup1 | pianogcc::qup1Engine(3), kSe3Vote = pianogcc::qup1Engine(3);
constexpr uint32_t kRcgMask = 0x371f, kRcgXo = 1;   // dual-edge mode, source and HID divider; TCXO /1
constexpr uint32_t kPinMask = 0x3ff, kI2cPin = 7;   // function 1, pull up, 2 mA, input
constexpr uint64_t kIoOutput = kQup + 0x24, kCgc = kQup + 0x28, kSeStatus = kQup + 0x40, kSerialClk = kQup + 0x48,
                   kIfDisable = kQup + 0x64, kProtocol = kQup + 0x68, kClkSelect = kQup + 0x7c, kByteGran = kQup + 0x254,
                   kDmaMode = kQup + 0x258, kTxPack = kQup + 0x260, kRxPack = kQup + 0x284, kTxLen = kQup + 0x26c,
                   kRxLen = kQup + 0x270, kScl = kQup + 0x278, kMCommand = kQup + 0x600, kMControl = kQup + 0x604,
                   kMIrq = kQup + 0x610, kMIrqClear = kQup + 0x618, kTxFifo = kQup + 0x700, kRxFifo = kQup + 0x780,
                   kTxCount = kQup + 0x800, kRxCount = kQup + 0x804, kIoStatus = kQup + 0x908, kGsiEvents = kQup + 0xe18,
                   kSeIrq = kQup + 0xe1c;
constexpr uint32_t kSequencersActive = 1u | (1u << 12), kBusHigh = 3, kTxWords = 0x0fffffff, kRxWords = 0x01ffffff;
constexpr uint32_t kCommandDone = 1, kCommandAbort = 1u << 5, kTransferError = 0x3300343e;   // command, NACK/bus/arb and FIFO errors
constexpr unsigned kI2cWrite = 1, kI2cRead = 2, kI2cStop = 7, kStopStretch = 1u << 2;
constexpr uint32_t packByte(unsigned i) { return ((7 + 8 * i) << 5) | 0x1e; }
constexpr uint32_t kPack0 = packByte(0) | packByte(1) << 10, kPack1 = packByte(2) | (packByte(3) | 1) << 10;
constexpr unsigned kI2cPolls = 500;   // 5 ms for 1 or 2 bytes including clock stretching

template <class Hal> class Switch {
 public:
  explicit Switch(Hal &hal) : h_(hal) {}
  Switch(const Switch &) = delete;
  Switch &operator=(const Switch &) = delete;

  // Null, or the step that failed. The bus is borrowed for the setting: pins, the clock root and the engine's words are as before after
  // it, and its clocks are off unless another driver counts on them (the boot chain leaves the engine's on, which nobody needs).
  const char *route(Aux aux)
  {
    if (!give()) return "the bus is still held from the last setting";
    const char *failure = !take() ? "the I2C bus or the chip" : !write(aux) ? "the switch's registers" : nullptr;
    if (!give() && !failure) failure = "the bus's return";
    return failure;
  }

 private:
  struct Change {
    uint64_t reg;
    uint32_t mask, saved;
    uint64_t rcg;
  };
  Hal &h_;
  Change changes_[20] = {};
  unsigned count_ = 0;
  bool touched_ = false, held_ = false;   // a command ran; it may have left SCL stretched
  bool voted_ = false;                    // this setting counts on the wrapper's and the engine's clocks

  static bool matches(uint32_t word, uint32_t mask, uint32_t value) { return word != UINT32_MAX && (word & mask) == value; }
  static bool votedOn(uint32_t word) { return word != UINT32_MAX && !(word & pianohw::kCbcrClkOff); }
  bool wait(uint64_t reg, uint32_t mask, uint32_t value, unsigned attempts = 100)
  {
    for (unsigned i = 0; i != attempts; ++i) {
      if (matches(h_.rd(reg), mask, value)) return true;
      h_.delayUs(10);
    }
    return false;
  }
  bool updateRcg(uint64_t cmd)
  {
    const uint32_t word = h_.rd(cmd);
    if (word == UINT32_MAX) return false;
    h_.wr(cmd, word | 1);
    return wait(cmd, 1, 0);
  }
  bool set(uint64_t reg, uint32_t mask, uint32_t value, uint64_t rcg = 0)
  {
    if (count_ == sizeof changes_ / sizeof changes_[0]) return false;
    const uint32_t current = h_.rd(reg);
    const bool changed = current != UINT32_MAX && (current & mask) != value;
    if (changed) {
      changes_[count_++] = {reg, mask, current & mask, rcg};
      h_.wr(reg, (current & ~mask) | value);
    }
    return current != UINT32_MAX && (!rcg || !changed || updateRcg(rcg)) && matches(h_.rd(reg), mask, value);
  }
  bool clocked()
  {
    return matches(h_.rd(kVote), kVotes, kVotes) && votedOn(h_.rd(kMasterAhb)) && votedOn(h_.rd(kSlaveAhb)) && votedOn(h_.rd(kBranch));
  }

  bool vote(bool on)
  {
    if (on == voted_) return true;
    if (!h_.gccLock()) return false;
    const uint32_t word = h_.rd(kVote);
    if (word != UINT32_MAX) {
      h_.wr(kVote, on ? pianogcc::taken(sm8750_gcc_branch_users, word, kVotes) : pianogcc::given(sm8750_gcc_branch_users, word, kVotes, 0));
      voted_ = on;
    }
    h_.gccUnlock();
    return word != UINT32_MAX;
  }

  bool take()
  {
    using namespace pianousbhost;
    // Boot owns the DFS table. Use its XO level if selected, or program the legacy RCG only when DFS is disabled.
    const uint32_t dfs = h_.rd(kRcg + 0x14);
    if (dfs == UINT32_MAX) return false;
    const unsigned level = (dfs >> 1) & 0xf;
    if ((dfs & 1) && (level >= 8 || !matches(h_.rd(kRcg + 0x1c + 4 * level), kRcgMask, kRcgXo))) return false;
    if (!(dfs & 1)) {
      // An inherited SE vote can keep the root live. Use its XO configuration as it is, and only reparent a serial engine whose branch
      // is halted.
      const uint32_t cfg = h_.rd(kRcg + 4);
      if (!matches(cfg, kRcgMask, kRcgXo) &&
          (cfg == UINT32_MAX || !matches(h_.rd(kVote), kSe3Vote, 0) ||
           !matches(h_.rd(kBranch), pianohw::kCbcrClkOff, pianohw::kCbcrClkOff) || !set(kRcg + 4, kRcgMask, kRcgXo, kRcg))) return false;
    }
    if (!vote(true) || !wait(kMasterAhb, pianohw::kCbcrClkOff, 0) || !wait(kSlaveAhb, pianohw::kCbcrClkOff, 0) ||
        !wait(kBranch, pianohw::kCbcrClkOff, 0) || !clocked()) return false;

    if (!matches(h_.rd(kProtocol), 0xff00, 3u << 8) || !matches(h_.rd(kIfDisable), 1, 0) ||
        !matches(h_.rd(kSeStatus), kSequencersActive, 0) || !matches(h_.rd(kTxCount), kTxWords, 0) ||
        !matches(h_.rd(kRxCount), kRxWords, 0)) return false;

    if (!set(kSeIrq, 0xf, 0) || !set(kGsiEvents, 0xf, 0) || !set(kDmaMode, 1, 0) || !set(kCgc, 0x7f, 0x7f) ||
        !set(kIoOutput, 0x7f, 0x7f) || !set(kClkSelect, 7, 0) || !set(kSerialClk, 0xfff1, 0x71) ||
        !set(kScl, 0x3fffffff, (10u << 20) | (12u << 10) | 26u) || !set(kByteGran, 3, 0) || !set(kTxPack, 0xfffff, kPack0) ||
        !set(kTxPack + 4, 0xfffff, kPack1) || !set(kRxPack, 0xfffff, kPack0) || !set(kRxPack + 4, 0xfffff, kPack1) ||
        !set(tlmmCfg(kGpioMuxSda), kPinMask, kI2cPin) || !set(tlmmCfg(kGpioMuxScl), kPinMask, kI2cPin)) return false;
    uint8_t id = 0;
    return wait(kIoStatus, kBusHigh, kBusHigh) && readReg(kMuxIdReg, id) && id == kMuxIdDio4485;
  }
  bool give()
  {
    if (!stop()) return false;
    while (count_) {
      const Change &c = changes_[count_ - 1];
      if (c.reg >= kQup && c.reg < kQup + kQupBytes && !clocked()) return false;
      // The clock root goes back once the engine's branch has stopped; it was changed before the vote.
      if (c.reg == kRcg + 4 && (!vote(false) || !wait(kBranch, pianohw::kCbcrClkOff, pianohw::kCbcrClkOff))) return false;
      const uint32_t current = h_.rd(c.reg);
      if (current != UINT32_MAX && (current & c.mask) != c.saved) h_.wr(c.reg, (current & ~c.mask) | c.saved);
      const bool ok = matches(h_.rd(c.reg), c.mask, c.saved) && (!c.rcg || updateRcg(c.rcg));
      if (!ok) return false;
      --count_;
    }
    return vote(false);
  }

  bool command(unsigned opcode, unsigned flags, unsigned length, uint32_t data)
  {
    if (!clocked() || !matches(h_.rd(kSeStatus), kSequencersActive, 0)) return false;
    const uint32_t pending = h_.rd(kMIrq);
    if (pending == UINT32_MAX) return false;
    h_.wr(kMIrqClear, pending);
    if (opcode == kI2cRead) h_.wr(kRxLen, length);
    if (opcode == kI2cWrite) h_.wr(kTxLen, length);
    touched_ = held_ = true;
    h_.wr(kMCommand, (opcode << 27) | (unsigned(pianousbhost::kMuxAddress) << 9) | flags);
    if (opcode == kI2cWrite) h_.wr(kTxFifo, data);
    for (unsigned i = 0; i != kI2cPolls; ++i) {
      const uint32_t irq = h_.rd(kMIrq);
      if (irq == UINT32_MAX || (irq & kTransferError)) break;
      if ((irq & kCommandDone) && matches(h_.rd(kSeStatus), kSequencersActive, 0)) {
        h_.wr(kMIrqClear, irq);
        if (flags & kStopStretch) return true;
        if (!wait(kIoStatus, kBusHigh, kBusHigh)) break;
        held_ = false;
        return true;
      }
      h_.delayUs(10);
    }
    stop();
    return false;
  }
  bool stop()
  {
    if (!touched_) return true;
    if (!clocked()) return false;
    const uint32_t status = h_.rd(kSeStatus);
    if (status == UINT32_MAX) return false;
    if (status & 1) {
      h_.wr(kMControl, 2);
      if (!wait(kMIrq, kCommandAbort, kCommandAbort, kI2cPolls) || !wait(kSeStatus, kSequencersActive, 0)) return false;
    }
    if (held_ && !matches(h_.rd(kIoStatus), kBusHigh, kBusHigh)) {
      h_.wr(kMIrqClear, kCommandDone | kTransferError | kCommandAbort);
      h_.wr(kMCommand, kI2cStop << 27);
      if (!wait(kMIrq, kCommandDone | kTransferError, kCommandDone, kI2cPolls)) return false;
    }
    const uint32_t rx = h_.rd(kRxCount);
    if (!matches(rx, kRxWords, 0)) {
      if (!matches(rx, kRxWords, 1)) return false;
      (void)h_.rd(kRxFifo);
    }
    if (!wait(kSeStatus, kSequencersActive, 0) || !wait(kIoStatus, kBusHigh, kBusHigh) || !matches(h_.rd(kTxCount), kTxWords, 0) ||
        !matches(h_.rd(kRxCount), kRxWords, 0)) return false;
    h_.wr(kMIrqClear, kCommandDone | kTransferError | kCommandAbort);
    touched_ = held_ = false;
    return true;
  }
  bool readReg(uint8_t reg, uint8_t &value)
  {
    if (!command(kI2cWrite, kStopStretch, 1, reg) || !command(kI2cRead, 0, 1, 0) || !matches(h_.rd(kRxCount), kRxWords, 1)) return false;
    value = uint8_t(h_.rd(kRxFifo));
    return matches(h_.rd(kRxCount), kRxWords, 0);
  }
  bool writeReg(uint8_t reg, uint8_t value)
  {
    uint8_t now = 0;
    return command(kI2cWrite, 0, 2, reg | uint32_t(value) << 8) && readReg(reg, now) && now == value;
  }

  // The SBU pair open while its select changes (fsa4480_set), 35 us off and 15 us on: the part's switch times.
  bool write(Aux aux)
  {
    using namespace pianousbhost;
    uint8_t enabled = 0;
    if (!readReg(kMuxEnableReg, enabled) || !writeReg(kMuxEnableReg, uint8_t(enabled & ~kSbuBits))) return false;
    h_.delayUs(35);
    if (!writeReg(kMuxSelectReg, selectOf(aux)) || !writeReg(kMuxEnableReg, enableOf(aux))) return false;
    if (aux != Aux::off) h_.delayUs(15);
    return true;
  }
};

}  // namespace dio4485
