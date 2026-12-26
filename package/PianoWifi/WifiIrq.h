// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi's interrupt-driven sleep, the portable part (host tests: tests/irq_sleep_host.cpp). Adapted from
// onepluspad-2pro-macos drivers/soc/wifi/Sm8750Wifi/WifiIrq.h (commit f5787f23, read at c5dee36f; UPSTREAM) to this driver's receiver
// registers and counters (WifiMsix.h).
//   The root port's MSI receiver is taken as ath12k takes its one MSI vector (wifi7/pci.c, pci.c
// ath12k_pci_ext_interrupt_handler and ath12k_pci_ext_grp_napi_poll). The first MSI masks the receiver and wakes the ladder's
// thread; the thread empties the rings and takes the mask off only before it sleeps. An MSI that comes in between latches in the
// status and fires as the mask goes.
#pragma once
#include <stdint.h>
#include "WifiMsix.h"

namespace pianowifi {

// `io` is {read(off), write(off, value)} on the root port's DBI space. The owner serializes the calls: the interrupt handler
// runs on another CPU than the ladder's thread, and no register may be touched once the controller has lost its power.
struct MsiReceiver {
  bool open = false, masked = false;
  uint64_t taken = 0;   // interrupts since the boot

  // The receiver keeps a write to `address` from the bus and latches the vector instead.
  template <class Io>
  void start(const Io &io, uint64_t address)
  {
    io.write(kMsiRxIntrMask(0), ~0u);   // held while stale status goes
    io.write(kMsiRxAddrLo, uint32_t(address));
    io.write(kMsiRxAddrHi, uint32_t(address >> 32));
    io.write(kMsiRxIntrStatus(0), ~0u);
    io.write(kMsiRxIntrEnable(0), kMsixRxEnableWord);
    io.write(kMsiRxIntrMask(0), 0);
    masked = false;
    open = true;
  }
  template <class Io>
  void stop(const Io &io)
  {
    if (!open) return;
    open = false;
    io.write(kMsiRxIntrMask(0), ~0u);
    io.write(kMsiRxIntrEnable(0), 0);
    io.write(kMsiRxIntrStatus(0), ~0u);
    (void)io.read(kMsiRxIntrMask(0));   // the line is down before the owner goes on to the power
  }
  // From the handler: the vectors that had latched, 0 when the line was not the receiver's.
  template <class Io>
  uint32_t take(const Io &io)
  {
    if (!open) return 0;
    const uint32_t vectors = io.read(kMsiRxIntrStatus(0));
    if (!vectors) return 0;
    masked = true;
    io.write(kMsiRxIntrMask(0), ~0u);
    io.write(kMsiRxIntrStatus(0), vectors);
    (void)io.read(kMsiRxIntrMask(0));   // a level line: down before the end of the interrupt
    __atomic_add_fetch(&taken, 1, __ATOMIC_RELEASE);
    return vectors;
  }
  // The rings are empty and the thread is about to sleep.
  template <class Io>
  void arm(const Io &io)
  {
    if (!open || !masked) return;
    masked = false;
    io.write(kMsiRxIntrMask(0), 0);
  }
  uint64_t count() const { return __atomic_load_n(&taken, __ATOMIC_ACQUIRE); }
};

// The longest sleep: the clock of everything counted in seconds (scan periods, join timeouts), and the most a lost interrupt
// can hold a frame back, about the first timeout of a TCP connection (RFC 6298 section 2: 1 s).
constexpr uint32_t kSleepMaxMs = 1000;
// The longest sleep after an interrupt was lost, until one comes again: the receive ring's 2048 entries hold 12 ms at 2 Gbit/s.
constexpr uint32_t kSleepLostMs = 10;
// A ring's interrupt waits at most 4 ms (msixRingFor's status timer): a shorter sleep says nothing about a lost one.
constexpr uint32_t kSleepJudgedMs = 5;
// Between two turns of a state machine that moves a step a turn.
constexpr uint32_t kSleepStepMs = 2;
// So many lost in a row are reported: one alone may be an entry that came as the sleep ran out.
constexpr uint32_t kSleepLostReport = 3;

enum class Slept : uint8_t { no, interrupt, kick, clock, lost };   // what ended the sleep; lost: the clock, with entries nobody announced

struct SleepWatch {
  uint32_t lost = 0, inARow = 0;   // interrupts lost since the boot, and since the last one that came
  uint64_t taken = 0;              // the receiver's count as the last sleep ended

  uint32_t longest() const { return inARow ? kSleepLostMs : kSleepMaxMs; }
};

// The ladder's thread's sleep after a turn, `ms` at most, unless there is something for another turn. `port`:
//   kicked()      an interrupt or another thread came since the turn began
//   entries()     a ring has something for the next turn
//   arm()         the receiver may interrupt again
//   wait(ms)      sleeps until kicked() or the time is up; true when kicked
//   live()        the interrupt's line is attached and on
//   interrupts()  the receiver's count
template <class Port>
inline Slept sleepForWork(SleepWatch &watch, const Port &port, uint32_t ms)
{
  if (port.kicked() || port.entries()) return Slept::no;
  port.arm();
  if (port.entries()) return Slept::no;   // written while the receiver was masked
  const uint32_t longest = port.live() ? watch.longest() : kSleepLostMs;
  if (ms > longest) ms = longest;
  const bool kicked = port.wait(ms);
  const uint64_t taken = port.interrupts();
  const bool interrupted = taken != watch.taken;
  watch.taken = taken;
  if (interrupted) watch.inARow = 0;
  if (interrupted) return Slept::interrupt;
  if (kicked) return Slept::kick;
  if (ms < kSleepJudgedMs || !port.entries()) return Slept::clock;
  ++watch.lost;
  ++watch.inARow;
  return Slept::lost;
}

// `ms` shortened to the first of the turn's deadlines (0: none). The turn compared them with its own clock `turnAt`; one that
// passed between then and `now` has not been looked at yet, so there is no sleep at all (0) and the next turn takes it.
inline uint32_t sleepUntilDue(uint32_t ms, uint64_t turnAt, uint64_t now, const uint64_t *dues, unsigned count)
{
  for (unsigned i = 0; i < count; ++i) {
    const uint64_t due = dues[i];
    if (due <= turnAt) continue;
    if (due <= now) return 0;
    if (due - now < ms) ms = uint32_t(due - now);
  }
  return ms;
}

}  // namespace pianowifi
