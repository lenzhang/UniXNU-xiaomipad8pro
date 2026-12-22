// SPDX-License-Identifier: GPL-2.0-or-later
// The CSID's interrupt (SM8750 CAMSS): what the primary handler does, the events it hands on, and its synchronisation with a
// teardown. Portable: the kernel (PianoCamera.cpp) gives it the block's registers, a time stamp and a wake-up; the host tests a model.
//
// Facts (docs/drivers/camera.md, "The frame interrupt"): one SPI per CSID, rising edge (sm8750.dtsi, the same in our boot DTB).
// The order is camss-csid-980.c's csid_isr: read TOP, write it to TOP_CLEAR; the same for BUF_DONE and for the path; IRQ_CMD = 1
// last, which applies the staged CLEAR words. The status is read once per interrupt, as there: a second read could see the bits
// whose clear is still on its way and count a frame twice. A lost edge is the stall detector's to find (CameraStream.h).
//
// While the line is armed only the handler clears status: the CLEAR words are shared by every IRQ_CMD, so a second writer could
// drop an event it never read.
#pragma once
#include <stdint.h>
#include "CameraHw.h"
#include "CameraPix.h"

namespace pianocamera {

struct CsidIrqRegs {
  const char *name;
  uint32_t intid;                 // the GIC's number: the device tree's SPI + 32
  uint64_t pa;
  uint32_t topStatus, topClear, topMask, bufStatus, bufClear, bufMask, pathStatus, pathClear, rxStatus;
  uint32_t rstDone, topBufDone, bufDone;      // TOP: reset done, buffer done; BUF_DONE: our path's
  uint32_t sof, eof, rupDone, errors, fatal;  // the path's; a frame with a fatal bit is not delivered
  bool sofIrq;                    // SOF raises the line itself (the full CSID); else it is only read at the next buffer done
};

// The full CSIDs of the pixel path (TFE0 rear, TFE1 front) and the lite one of the RAW path. The lite's RDI bit in TOP is not
// documented (the reference masks only reset and buffer done there), so its interrupts are buffer done's alone; and the reference
// takes no frame error from a lite, so its error bits are counted, not acted on.
constexpr CsidIrqRegs fullCsidIrq(const char *name, uint32_t spi, uint64_t pa)
{
  return {name, spi + 32, pa, pix::kCsidTopStatus, pix::kCsidTopClear, pix::kCsidTopMask, pix::kCsidBufStatus, pix::kCsidBufClear,
          pix::kCsidBufMask, pix::kCsidIppStatus, pix::kCsidIppClear, pix::kCsidRxStatus, pix::kCsidTopRstDone, pix::kCsidTopBufDone,
          pix::kCsidBufIppFd, pix::kIppSof, pix::kIppEof, pix::kIppRupDone, pix::kIppFatal | pix::kIppNonFatal, pix::kIppFatal, true};
}
constexpr unsigned kCsidIrqCount = 3, kCsidIrqLite = 2;
constexpr CsidIrqRegs kCsidIrqs[kCsidIrqCount] = {
  fullCsidIrq("csid0", 601, pix::kTfe[0].csid),
  fullCsidIrq("csid1", 603, pix::kTfe[1].csid),
  {"csid-lite0", 605 + 32, kCsidLite0, kCsidTopStatus, kCsidTopClear, kCsidTopMask, kCsidBufStatus, kCsidBufClear, kCsidBufMask,
   kCsidRdiStatus, kCsidRdiClear, kCsidRxStatus, kCsidRstDone, kCsidTopBufDone, kCsidBufRdi0, kRdiInputSof, kRdiInputEof, kRdiRupDone,
   kRdiErrors, 0, false},
};
static_assert(kCsidIrqCmd == pix::kCsidIrqCmd && kCsidRstCfg == pix::kCsidRstCfg && kCsidRstCmd == pix::kCsidRstCmd);

struct CsidEvent {
  uint64_t ticks = 0;             // when the handler ran
  uint32_t top = 0, buf = 0, path = 0;
};

struct CsidIrqCounts {
  uint32_t interrupts = 0, done = 0;   // handled with a status set; those with our path's buffer done
  uint32_t empty = 0;                  // no status set
  uint32_t offClock = 0;               // arrived while not armed: no register touched
  uint32_t dropped = 0;                // the ring was full (the consumer did not run for more than a second)
};

class CsidIrq {
 public:
  static constexpr uint32_t kRing = 64;

  // The block is powered and clocked, the line still masked.
  void arm(const CsidIrqRegs &r)
  {
    head_ = tail_ = carryTop_ = carryPath_ = 0;
    counts_ = {};
    __atomic_store_n(&regs_, &r, __ATOMIC_SEQ_CST);
  }

  // From here on no handler touches the block: one that runs now finds it disarmed, one already inside is waited for. The caller
  // masks the line first and takes the clocks away only after this. Not callable from the handler.
  template <class Relax>
  void disarm(Relax relax)
  {
    __atomic_store_n(&regs_, static_cast<const CsidIrqRegs *>(nullptr), __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&inside_, __ATOMIC_SEQ_CST)) relax();
  }
  bool armed() const { return __atomic_load_n(&regs_, __ATOMIC_ACQUIRE) != nullptr; }

  // Primary interrupt context, for one line at a time (every SPI is routed to the boot CPU). True: wake the consumer. Start of
  // frame is only queued (its time matters, its work waits for the frame); the rest without either travels with the next event.
  template <class Rd, class Wr>
  bool handle(const CsidIrqRegs &line, uint64_t ticks, Rd rd, Wr wr)
  {
    __atomic_store_n(&inside_, 1u, __ATOMIC_SEQ_CST);
    const bool wake = __atomic_load_n(&regs_, __ATOMIC_SEQ_CST) == &line ? take(line, ticks, rd, wr) : (bump(counts_.offClock), false);
    __atomic_store_n(&inside_, 0u, __ATOMIC_SEQ_CST);
    return wake;
  }

  // The one consumer (the camera thread or its work loop, whichever owns the stream).
  bool next(CsidEvent &e)
  {
    const uint32_t tail = tail_;
    if (tail == __atomic_load_n(&head_, __ATOMIC_ACQUIRE)) return false;
    e = ring_[tail % kRing];
    __atomic_store_n(&tail_, tail + 1, __ATOMIC_RELEASE);
    return true;
  }

  const CsidIrqCounts &counts() const { return counts_; }   // stable once disarmed

 private:
  static void bump(uint32_t &n) { __atomic_store_n(&n, n + 1, __ATOMIC_RELAXED); }

  template <class Rd, class Wr>
  bool take(const CsidIrqRegs &r, uint64_t ticks, Rd rd, Wr wr)
  {
    const uint32_t top = rd(r.topStatus);
    wr(r.topClear, top);
    const uint32_t buf = rd(r.bufStatus);
    wr(r.bufClear, buf);
    const uint32_t path = rd(r.pathStatus);
    wr(r.pathClear, path);
    wr(kCsidIrqCmd, 1);
    if (!(top | buf | path)) {
      bump(counts_.empty);
      return false;
    }
    bump(counts_.interrupts);
    const bool done = buf & r.bufDone, wake = done || (top & r.rstDone);
    if (done) bump(counts_.done);
    carryTop_ |= top;
    carryPath_ |= path;
    if (!wake && !(r.sofIrq && (path & r.sof))) return false;
    const uint32_t head = head_;
    if (head - __atomic_load_n(&tail_, __ATOMIC_ACQUIRE) == kRing) {
      bump(counts_.dropped);
      return wake;
    }
    ring_[head % kRing] = {ticks, carryTop_, buf, carryPath_};
    carryTop_ = carryPath_ = 0;
    __atomic_store_n(&head_, head + 1, __ATOMIC_RELEASE);
    return wake;
  }

  const CsidIrqRegs *regs_ = nullptr;
  uint32_t inside_ = 0;
  uint32_t head_ = 0, tail_ = 0;
  uint32_t carryTop_ = 0, carryPath_ = 0;   // the handler's
  CsidEvent ring_[kRing];
  CsidIrqCounts counts_;
};

}  // namespace pianocamera
