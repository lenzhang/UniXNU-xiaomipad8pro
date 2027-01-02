// SPDX-License-Identifier: BSD-2-Clause-Patent
// A system sleep with the controller's power on (W-639), so that a Bluetooth keyboard or mouse ends it. As Linux (hci_qca.c
// qca_suspend / qca_resume) and the stock system do it: the host's SLEEP_IND, the controller's within 200 ms, then the UART down with
// its clocks. BT_EN and the rails stay, and so do the links, the accept list and the page scan. When the controller has something for
// the host its WAKE_IND moves RX (gpio27), which the stock device tree names as the wake source (hs_uart_wakeup, wakeup byte FD) and
// kernel patch 0238 arms in the PDC. Portable: host tests in tests/bt_sleep_host.cpp.
#pragma once
#include "BtBringup.h"

namespace pianobt {

constexpr unsigned kIbsSleepMs = 200;   // hci_qca.c IBS_BTSOC_TX_IDLE_TIMEOUT_MS

// TLMM for the sleep: every pad a GPIO input, as the stock "default" state of this UART. TX is held high (an idle line; low would be
// a break), RTS low (the controller may send: else it could not even wake the host). CTS and RX are the controller's to drive.
inline void parkPins(const Hw &hw)
{
  constexpr int pull[4] = {0, -1, 1, 0};   // CTS, RTS, TX, RX
  static_assert(kPinCts == 0 && kPinRx == 3);
  for (unsigned i = kPinCts; i <= kPinRx; ++i)
    hw.write(hw.ctx, kWinTlmm, kPins[i].gpio * kTlmmStride, pinConfig(pull[i], 0, kUartDriveMa, false),
             "UART pin: GPIO input for the sleep");
}

// Between two packets in both directions, with every WAKE_IND answered. The raw owner's stream is its own to empty.
inline bool portQuiet(const Port &p) { return atBoundary(p.txAt) && atBoundary(p.rxAt) && !p.ackDue && !p.rawHave; }

// The controller to its in-band sleep, then the UART down. `receive` gets what it still sends. After an error the controller is as
// awake as before and the caller cuts its power (safeOff).
inline int btPark(Bringup &b, const Hw &hw, int (*receive)(void *), void *context)
{
  Port &p = b.port;
  if (!b.up || b.parked || !p.raw || !p.inBand || !portQuiet(p)) return kBtNoSleep;
  const uint8_t sleep = kIbsSleepInd;
  if (const int error = portSendBytes(p, &sleep, 1, 100, receive, context)) return error;
  const uint64_t until = hw.nowUs(hw.ctx) + kIbsSleepMs * 1000;
  for (;;) {
    (void)portPoll(p);
    // Stopping the receiver takes what came last. A WAKE_IND among it starts it again.
    if (p.chipAsleep && portQuiet(p)) {
      portStopRx(p);
      if (p.chipAsleep && portQuiet(p)) break;
      portStartRx(p);
    }
    if (p.rxOverrun) return kBtRxOverrun;
    if (receive) {
      if (const int error = receive(context)) return error;
    }
    // It woke for one more packet. The answer needs no WAKE_IND of ours first (hci_qca.c device_want_to_wakeup).
    if (p.ackDue) {
      if (const int error = portAck(p, receive, context)) return error;
    }
    if (cancelled(hw)) return kBtCancelled;
    if (hw.nowUs(hw.ctx) >= until) return kBtNoSleep;
    hw.udelay(hw.ctx, 50);
  }
  hw.write(hw.ctx, kWinSe, kSeIrqEn, 0, "interrupt outputs off (polled)");
  parkPins(hw);
  b.uart.engineUp = false;
  if (b.uart.added) {
    if (hw.voteLock && hw.voteLock(hw.ctx, 1)) return kBtVoteLock;
    const uint32_t v = hw.read(hw.ctx, kWinGcc, kGccQup2Vote);
    hw.write(hw.ctx, kWinGcc, kGccQup2Vote, v & ~b.uart.added, "GCC QUP2 votes: withdraw this driver's");
    if (hw.voteLock) hw.voteLock(hw.ctx, 0);
    b.uart.added = 0;
    b.uart.clocked = false;
  }
  p.raw = nullptr;
  b.up = false;
  b.parked = true;
  return kBtOk;
}

// The UART up again at the operating speed, its registers written anew (nothing is taken to have survived the sleep), the pins last,
// then WAKE_IND until the controller answers. `raw` is the owner's stream from the first byte on. After an error the power is cut.
inline int btResume(Bringup &b, const Hw &hw, Options o, uint8_t *raw, size_t cap)
{
  Port &p = b.port;
  if (!b.parked) return kBtArgument;
  o.loopback = false;
  o.stopAfter = 0;
  o.uartBaud = p.baud;
  p.ackDue = p.chipAsleep = false;
  p.txAt = p.rxAt = {};
  if (const int error = uartUp(b, hw, o)) return error;   // it has cut the power
  p.raw = raw;
  p.rawCap = cap;
  p.rawHave = 0;
  if (const int error = portWake(p)) {
    safeOff(b, hw, o);
    return error;
  }
  b.parked = false;
  b.up = true;
  return kBtOk;
}

// A device or a controller that wakes the tablet again and again without anyone there must not empty the battery: a wake costs about
// ten seconds of a running system. Linux and the stock system have no limit of their own, so this is ours: five wakes in a row without
// the display, one more for each half hour. Then the next sleep cuts the controller's power, and only the tablet's own keys wake it.
class WakeBudget {
 public:
  static constexpr unsigned kWakes = 5;
  static constexpr uint64_t kRefillMs = 30 * 60 * 1000;
  bool allows(uint64_t nowMs)
  {
    while (used_ && nowMs - since_ >= kRefillMs) {
      --used_;
      since_ += kRefillMs;
    }
    return used_ < kWakes;
  }
  void woke(uint64_t nowMs)
  {
    if (allows(nowMs) && !used_++) since_ = nowMs;
  }
  void lit() { used_ = 0; }
  unsigned used() const { return used_; }

 private:
  unsigned used_ = 0;
  uint64_t since_ = 0;
};

}  // namespace pianobt
