// SPDX-License-Identifier: GPL-2.0-or-later
// Piano's four FS19xx on I2C master hub SE0. Linux sm8750.dtsi,
// gcc-sm8750.c, i2c-qcom-geni.c and geni-se.h are the register reference.
// Like PianoDp's DIO4485, poll master status with delivery to the GIC off.
// Only the engine moves the pins. Each FS19xx message fits one FIFO word.
#pragma once
#include "Fs19xx.h"
#include "../include/PianoGccBranches.h"

namespace pianoaudio::hub {
constexpr uint64_t kEngine = 0x980000, kGcc = 0x100000;
constexpr unsigned kVote = pianogcc::kBranchVote, kAhb = 0x23000, kCore = 0x23004, kSe0 = 0x17004, kRcg = 0x17008;
constexpr uint32_t kClocks = pianogcc::kHub | pianogcc::hubEngine(0);
constexpr unsigned kStatus = 0x40, kProtocol = 0x68, kTxLen = 0x26c, kRxLen = 0x270;
constexpr unsigned kCommand = 0x600, kControl = 0x604, kIrq = 0x610, kClear = 0x618;
constexpr unsigned kTx = 0x700, kRx = 0x780, kTxCount = 0x800, kRxCount = 0x804, kLines = 0x908, kLength = 0x910;
constexpr uint32_t kActive = 1 | (1u << 12), kRxWords = 0x1ffffff, kTxWords = 0xfffffff;
constexpr uint32_t kDone = 1, kFailed = 1u << 3, kAborted = 1u << 5, kNack = 1u << 10, kArbitration = 1u << 13;
constexpr uint32_t kErrors = 0x3e | (1u << 9) | kNack | (1u << 12) | kArbitration | (3u << 24) | (3u << 28);
constexpr unsigned kWrite = 1, kRead = 2, kStop = 7, kHold = 4;
constexpr unsigned kTimeoutUs = 300000;  // i2c-qcom-geni.c I2C_TIMEOUT_MIN_USEC dominates for 1–3 bytes

// Linux GENI_DEFAULT_BW = 1 kB/s average and peak. Both endpoints are
// one 4-byte channel. bcm-voter.c rounds nonzero requests up to at least
// one at each division. BCM words carry 14 bits each for average and peak.
inline uint32_t bandwidth(uint32_t current, uint16_t width, uint32_t unit, unsigned scale)
{
  const unsigned scaled = (width < 4 ? 1 : width / 4) * scale;
  const unsigned vote = scaled < unit ? 1 : scaled / unit;
  const unsigned floor = vote > 0x3fff ? 0x3fff : vote;
  const unsigned avg = (current >> 14) & 0x3fff, peak = current & 0x3fff;
  return 0x60000000u | ((avg < floor ? floor : avg) << 14) | (peak < floor ? floor : peak);
}

inline bool branchOn(uint32_t v)
{
  // clk-branch.c clk_branch2_check_halt: CLK_OFF clear or NoC FSM ON.
  return !(v & (1u << 31)) || ((v >> 28) & 7) == 2;
}

template<class Io> bool clocked(Io &io)
{
  // Accessing an unclocked engine can hang the CPU. Only S-AHB has HWCG.
  const auto vote = io.gcc(kVote), ahb = io.gcc(kAhb);
  return vote != UINT32_MAX && (vote & kClocks) == kClocks && ahb != UINT32_MAX &&
         ((ahb & 2) || branchOn(ahb)) && branchOn(io.gcc(kCore)) && branchOn(io.gcc(kSe0));
}

// Four 8-bit MSB-first bytes starting at bits 7,15,23,31, with STOP on the last vector.
constexpr unsigned pack(unsigned bit) { return (bit << 5) | (1 << 4) | (7 << 1); }

template<class Io> const char *setup(Io &io)
{
  // SE0 has a single 19.2 MHz TCXO root (no DFS). HID 0 and 1 both pass XO through.
  // Program the dedicated root only if needed, never change a running client's clock.
  const uint32_t cfg = io.gcc(kRcg + 4);
  if ((cfg & 0x371f) > 1) {
    if (cfg == UINT32_MAX || !(io.gcc(kSe0) & (1u << 31))) return "SE0 root busy";
    io.setGcc(kRcg + 4, (cfg & ~0x371fu) | 1);
    io.setGcc(kRcg, io.gcc(kRcg) | 1);
    for (unsigned i = 0; io.gcc(kRcg) & 1; ++i) {
      if (i == 500) return "XO update timed out"; // clk-rcg2.c update_config
      io.delayUs(1);
    }
  }
  if (!io.vote(kClocks)) return "GCC vote busy";
  for (unsigned i = 0; !clocked(io); ++i) {
    if (i == 200) return "hub clocks off"; // clk-branch.c clk_branch_wait
    io.delayUs(1);
  }
  if (((io.get(kProtocol) >> 8) & 255) != 3) return "SE0 missing I2C firmware";
  if (io.get(kStatus) & kActive) return "SE0 busy";

  io.put(0xe1c, 0);  // interrupt delivery
  io.put(0xe18, 0);  // GSI events
  io.put(0x28, io.get(0x28) | 0x7f); // GENI clock gates
  io.put(0x24, 0x7f);
  io.put(0x20, 1);   // force idle outputs before muxing
  io.put(0x258, io.get(0x258) & ~1u); // FIFO, no DMA
  io.put(0x810, 15); // hub has 16 entries, no HW_PARAM_0
  io.put(0x814, 16);
  io.put(0x254, 0);
  constexpr unsigned packing[] = {0x260, 0x284};
  for (unsigned base : packing) {
    io.put(base, pack(7) | (pack(15) << 10));
    io.put(base + 4, pack(23) | ((pack(31) | 1) << 10));
  }
  io.put(0x7c, 0);   // 19.2 MHz, Linux fast-mode divider and SCL high/low/cycle counts
  io.put(0x48, (2u << 4) | 1);
  io.put(0x278, (5u << 20) | (11u << 10) | 22);
  return nullptr;
}

struct Result {
  int rc = FS19XX_BUS_INCOMPLETE;
  uint32_t irq = 0, byte = 0;
  bool nack = false, reading = false;
};

template<class Io> uint32_t completion(Io &io, uint32_t events)
{
  const auto start = io.nowUs();
  uint32_t irq;
  do {
    irq = io.get(kIrq);
    if (irq == UINT32_MAX || ((irq & events) && !(io.get(kStatus) & kActive))) return irq;
  } while (io.nowUs() - start < kTimeoutUs);
  // A failed command may signal a bus error without retiring. Keep its
  // cause across the abort, especially arbitration loss (no STOP).
  return irq & ~(kDone | kAborted);
}

// As in PianoDp::stopDio, abort an active command and release a stretched
// bus. Never drive a STOP after losing arbitration to another master.
template<class Io> void finishError(Io &io, uint32_t irq)
{
  if (io.get(kStatus) & 1) {
    io.put(kControl, 2);
    if (!(completion(io, kAborted) & kAborted)) return;
  }
  if (io.get(kStatus) & kActive) return;
  if (!(irq & kArbitration) && (io.get(kLines) & 3) != 3) {
    io.put(kClear, io.get(kIrq));
    io.put(kCommand, kStop << 27);
    completion(io, kDone | kErrors);
  }
  if ((io.get(kRxCount) & kRxWords) == 1) io.get(kRx);
}

template<class Io> Result transfer(Io &io, uint8_t address, const uint8_t *out, unsigned outLen, uint8_t *in, unsigned inLen)
{
  Result r;
  if (!clocked(io) || (io.get(kStatus) & kActive) || (io.get(kTxCount) & kTxWords) || (io.get(kRxCount) & kRxWords))
    return r;

  uint32_t word = 0;
  if (outLen > sizeof word || inLen > sizeof word) return r;
  for (unsigned i = 0; i < outLen; ++i) word |= uint32_t(out[i]) << (8 * i);
  // WRITE(register[, hi, lo]). For a register read, leave SCL held and
  // issue READ with a repeated START, exactly as geni_i2c_fifo_xfer does.
  for (unsigned leg = 0; leg < (inLen ? 2u : 1u); ++leg) {
    r.reading = leg != 0;
    io.put(kClear, io.get(kIrq));
    io.put(leg ? kRxLen : kTxLen, leg ? inLen : outLen);
    io.put(kCommand, ((leg ? kRead : kWrite) << 27) | (unsigned(address) << 9) | (!leg && inLen ? kHold : 0));
    if (!leg) io.put(kTx, word);
    r.irq = completion(io, kDone | kErrors);
    if (!(r.irq & kDone) || (r.irq & kErrors)) {
      // GP_LENGTH zero means address. An RX data NACK is the controller's
      // own final bit. Only a last TX byte NACK can be a completed I2CR.
      if (r.irq != UINT32_MAX && (r.irq & kNack)) {
        r.byte = io.get(kLength);
        r.nack = !leg || !r.byte;
        if (!(r.irq & (kErrors & ~(kNack | kFailed)))) {
          if (!r.nack && (r.irq & kDone)) break; // still require RX bytes below
          if (!inLen && (r.irq & kDone) && r.byte == outLen) r.rc = -1;
        }
      }
      finishError(io, r.irq);
      return r;
    }
  }
  if (inLen) {
    const uint32_t rx = io.get(kRxCount);
    if ((rx & kRxWords) != 1) return r;
    word = io.get(kRx);
    const unsigned valid = (rx >> 28) & 7;
    if ((rx >> 31) && valid && valid < inLen) return r;
    for (unsigned i = 0; i < inLen; ++i) in[i] = uint8_t(word >> (8 * i));
  }
  r.rc = 0;
  return r;
}
}  // namespace pianoaudio::hub
