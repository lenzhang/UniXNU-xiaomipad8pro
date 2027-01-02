// SPDX-License-Identifier: BSD-2-Clause-Patent
// A system sleep with the controller's power on (W-639): its links, its pairings' accept list and its configuration go on, and the
// daemon's file with them. Two ways.
//   In band, as Linux (hci_qca.c qca_suspend / qca_resume) and the stock system: the host's SLEEP_IND, the controller's within 200 ms,
//   then the UART down with its clocks. When the controller has something for the host its WAKE_IND moves RX (gpio27), which the stock
//   device tree names as the wake source (hs_uart_wakeup, wakeup byte FD) and kernel patch 0238 arms in the PDC.
//   Held, for a controller that did not go to sleep: RTS not ready, then the UART down. It keeps what it has for the host until the
//   wake, and nothing of its can wake the tablet. From yzddmr6/onepluspad-2pro-macos (BSD-2-Clause-Patent; UPSTREAM), BtBringup.h
//   uartSuspend / uartResume.
// Portable: host tests in tests/bt_sleep_host.cpp.
#pragma once
#include "BtBringup.h"
#ifndef KERNEL   // the kernel has its snprintf from libkern, which the driver includes first
#include <stdio.h>
#endif

namespace pianobt {

// hci_qca.c IBS_BTSOC_TX_IDLE_TIMEOUT_MS. With the stock system this controller sleeps 40 to 176 ms after its last WAKE_IND (295 times
// in one log of this tablet model).
constexpr unsigned kIbsSleepMs = 200;

// TLMM for the sleep: every pad a GPIO input, as the stock "default" state of this UART. TX is held high (an idle line; low would be
// a break). RTS low: the controller may send its WAKE_IND; high: it may not send. CTS and RX are the controller's to drive.
inline void parkPins(const Hw &hw, bool mayWake)
{
  const int pull[4] = {0, mayWake ? -1 : 1, 1, 0};   // CTS, RTS, TX, RX
  static_assert(kPinCts == 0 && kPinRx == 3);
  for (unsigned i = kPinCts; i <= kPinRx; ++i)
    hw.write(hw.ctx, kWinTlmm, kPins[i].gpio * kTlmmStride, pinConfig(pull[i], 0, kUartDriveMa, false),
             "UART pin: GPIO input for the sleep");
}

// The UART stopped, its sequencers idle: its clocks go, and the pads are the sleep's.
inline int uartDown(Bringup &b, const Hw &hw, bool mayWake)
{
  hw.write(hw.ctx, kWinSe, kSeIrqEn, 0, "interrupt outputs off (polled)");
  parkPins(hw, mayWake);
  b.uart.engineUp = false;
  if (b.uart.added) {
    if (hw.voteLock && hw.voteLock(hw.ctx, 1)) return kBtVoteLock;
    const uint32_t v = hw.read(hw.ctx, kWinGcc, kGccQup2Vote);
    hw.write(hw.ctx, kWinGcc, kGccQup2Vote, v & ~b.uart.added, "GCC QUP2 votes: withdraw this driver's");
    if (hw.voteLock) hw.voteLock(hw.ctx, 0);
    b.uart.added = 0;
    b.uart.clocked = false;
  }
  b.up = false;
  b.parked = true;
  return kBtOk;
}

// Between two packets in both directions, with every WAKE_IND answered. The raw owner's stream is its own to empty.
inline bool portQuiet(const Port &p) { return atBoundary(p.txAt) && atBoundary(p.rxAt) && !p.ackDue && !p.rawHave; }

// The controller to its in-band sleep, then the UART down. `receive` gets what it still sends. kBtNoSleep: it stayed awake, for btHold;
// another error: its power is to be cut (safeOff). Port::park says what it did.
inline int btPark(Bringup &b, const Hw &hw, int (*receive)(void *), void *context, unsigned waitMs = kIbsSleepMs)
{
  Port &p = b.port;
  p.park = {};
  if (!b.up || b.parked || !p.raw || !p.inBand || !portQuiet(p)) return kBtNoSleep;
  struct Watch {   // the counting ends with the wait, however that ends
    Port &p;
    const Hw &hw;
    const uint64_t t0;
    uint32_t ms() const { return uint32_t((hw.nowUs(hw.ctx) - t0) / 1000); }
    ~Watch()
    {
      p.park.on = false;
      p.park.waitedMs = ms();
      p.park.slept = p.chipAsleep;
    }
  } watch{p, hw, hw.nowUs(hw.ctx)};
  p.park.on = p.park.sent = p.hostAsleep = true;
  const uint8_t sleep = kIbsSleepInd;
  if (const int error = portSendBytes(p, &sleep, 1, 100, receive, context)) return error;
  const uint64_t until = hw.nowUs(hw.ctx) + waitMs * 1000;
  for (;;) {
    const uint32_t sleeps = p.sleepInds;
    (void)portPoll(p);
    if (p.sleepInds != sleeps) p.park.sleepMs = watch.ms();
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
    if (watch.ms() < kIbsSleepMs) hw.udelay(hw.ctx, 50);
    else hw.msleep(hw.ctx, 1);   // the test's longer wait leaves the CPU to others
  }
  return uartDown(b, hw, true);
}

// What stopping the receiver may still find: two snapshots of a FIFO whose depth has eight bits, four bytes a word. The raw stream's
// buffer has this much room past rawCap.
constexpr size_t kHoldTail = 2 * 255 * 4;

// The owner took N bytes of the raw stream. While it held more than rawCap, RFR stayed not ready, so that the next hold has its room.
inline void portConsume(Port &p, size_t n)
{
  const bool over = p.rawHave > p.rawCap;
  p.rawHave -= n;
  if (over && p.rawHave <= p.rawCap) detail::seWr(p, kUartManualRfr, 0, "RFR by the engine");
}

// The awake controller held by flow control, at any place of either stream: both go on where they stopped. rawBytes: the whole buffer.
inline int btHold(Bringup &b, const Hw &hw, size_t rawBytes)
{
  Port &p = b.port;
  if (!b.up || b.parked || !p.raw || rawBytes < p.rawCap) return kBtArgument;
  detail::seWr(p, kUartManualRfr, kRfrManual | kRfrNotReady, "RFR held not ready");
  portStopTx(p);
  const size_t limit = p.rawCap;
  p.rawCap = rawBytes;
  // It sees the line after the byte or two it is sending. The receiver stops once the line has been quiet for 200 us.
  const uint64_t t0 = hw.nowUs(hw.ctx);
  for (uint64_t last = t0, now = t0; now - last < 200 && now - t0 < 5000; now = hw.nowUs(hw.ctx)) {
    if (portPoll(p)) last = now;
    hw.udelay(hw.ctx, 10);
  }
  portStopRx(p);
  p.rawCap = limit;
  return p.rxOverrun ? kBtRxOverrun : uartDown(b, hw, false);
}

// The UART up again at the operating speed, its registers written anew (nothing is taken to have survived the sleep), the pins last.
// Then the controller may send, and WAKE_IND until it answers. After an error the power is cut.
inline int btResume(Bringup &b, const Hw &hw, Options o)
{
  Port &p = b.port;
  if (!b.parked) return kBtArgument;
  o.loopback = false;
  o.stopAfter = 0;
  o.uartBaud = p.baud;
  if (const int error = uartUp(b, hw, o, true)) return error;   // it has cut the power
  p.chipAsleep = false;
  if (p.rawHave <= p.rawCap) detail::seWr(p, kUartManualRfr, 0, "RFR by the engine");
  // The controller answers WAKE_IND awake, too. Without an answer bluetoothd would go on with a dead one. Not inside a packet of ours,
  // and not with a stream so full that the answer may find no room.
  if (p.hostAsleep || (b.setup.inBand == 1 && atBoundary(p.txAt) && p.rawHave < p.rawCap / 2)) {
    if (const int error = portWake(p)) {
      safeOff(b, hw, o);
      return error;
    }
  }
  b.parked = false;
  b.up = true;
  return kBtOk;
}

// machdep.piano_bt_park_test: the same way down and up without a system sleep. It listens ten times as long, so that a late SLEEP_IND
// shows as late and not as none. An error: the caller's fault path.
enum class ParkWay { inBand, held, cut };
inline const char *wayName(ParkWay w) { return w == ParkWay::inBand ? "in-band" : w == ParkWay::held ? "parked" : "cut"; }
constexpr unsigned kParkTestMs = 2000, kParkTestDownMs = 100;
inline int btParkTest(Bringup &b, const Hw &hw, const Options &o, size_t rawBytes, int (*receive)(void *), void *context,
                      ParkWay &way, uint32_t &backMs)
{
  way = ParkWay::inBand;
  backMs = 0;
  int error = btPark(b, hw, receive, context, kParkTestMs);
  if (error == kBtNoSleep) {
    way = ParkWay::held;
    error = btHold(b, hw, rawBytes);
  }
  if (!error) {
    hw.msleep(hw.ctx, kParkTestDownMs);
    const uint64_t t0 = hw.nowUs(hw.ctx);
    error = btResume(b, hw, o);
    backMs = uint32_t((hw.nowUs(hw.ctx) - t0) / 1000);
  }
  if (error) way = ParkWay::cut;
  return error;
}

// One line for each park (the kernel log, ioreg and the sysctl). No address, no name.
struct ParkHost {
  uint16_t last[4] = {};                // the daemon's last commands, newest first
  uint64_t lastUs = 0;
  const char *scan = "off";
  bool advertising = false;
  unsigned links = 0;
};
inline void hostCommand(ParkHost &h, uint16_t opcode, uint64_t nowUs)
{
  for (unsigned i = 3; i; --i) h.last[i] = h.last[i - 1];
  h.last[0] = opcode;
  h.lastUs = nowUs;
}
inline int formatPark(char *out, size_t cap, unsigned n, bool test, ParkWay way, const char *result, const Port &p, const ParkHost &h, uint64_t t0,
                      uint32_t backMs)
{
  const ParkTrace &t = p.park;
  char slept[12] = "never";
  if (t.slept) snprintf(slept, sizeof slept, "%u", t.sleepMs);
  return snprintf(out, cap, "n=%u %s way=%s result=\"%s\" slept-at-ms=%s waited-ms=%u rx=%u:%02x%02x%02x%02x after-w/s/a=%u/%u/%u "
                  "setup-w/s/a=%u/%u/%u host=%04x,%04x,%04x,%04x:%llums scan=%s adv=%u links=%u back-ms=%u", n, test ? "test" : "sleep",
                  wayName(way), result, slept, t.waitedMs, t.bytes, t.first[0], t.first[1], t.first[2], t.first[3], t.wakes, t.sleeps, t.acks,
                  p.wakeInds, p.sleepInds, p.wakeAcks, h.last[0], h.last[1], h.last[2], h.last[3],
                  h.lastUs && t0 > h.lastUs ? (unsigned long long)((t0 - h.lastUs) / 1000) : 0ull, h.scan, h.advertising ? 1u : 0u,
                  h.links, backMs);
}

// A device or a controller that wakes the tablet again and again without anyone there must not empty the battery: a wake costs about
// ten seconds of a running system. Linux and the stock system have no limit of their own, so this is ours: five wakes in a row without
// the display, one more for each half hour. Then the next sleep holds the controller, and only the tablet's own keys wake it.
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
