// SPDX-License-Identifier: BSD-2-Clause-Patent
// Where a headset's sound got lost (W-638). Counters only: no byte of either direction depends on them.
//
// A piece of sound passes three places, and each has its own number here:
//   feed  macOS -> this driver: the time between two data packets for the headset;
//   hold  this driver: how long host bytes waited for the answer to a command of our own, and the time one write took;
//   air   the controller: with packets in its hands, the time in which it reported none as done.
// The controller reports a packet it gave up with Flush Occurred (Core Specification Vol 4 Part E 7.7.17). Its clock runs from
// the first attempt to send (6.19), so a lost packet was lost in the air, whatever feed and hold say.
//
// The stream: bluetoothd raises the priority of the headset's link when sound starts and lowers it when it ends (StockH4.h,
// linkPriority). The WCN7860 has no such command, and HyperOS's own stack sends this chip none; the words tell us when to count.
#ifndef PIANO_BT_AUDIO_WATCH_H
#define PIANO_BT_AUDIO_WATCH_H

#include "HciH4.h"
// The kernel has its snprintf from libkern, which the driver includes first.
#ifndef KERNEL
#include <stdio.h>
#endif

namespace pianobt {

class BtAudioWatch {
 public:
  static constexpr uint64_t kLateMs = 60;       // two of an AAC stream's packets
  static constexpr uint64_t kHoldLateMs = 20;
  static constexpr uint64_t kPauseMs = 2000;    // no sound for so long is a pause, not a gap
  static constexpr uint64_t kBurstMs = 1000;    // lost packets closer than this are one event
  static constexpr unsigned kBursts = 8;
  // What else used the radio at that moment.
  struct Radio {
    bool scan, adv, ch6;   // an LE scan is on, an advertisement is on air, AirDrop's Wi-Fi is on channel 6
    unsigned leLinks;
  };

  void priority(uint16_t handle, bool high, uint64_t now)
  {
    handle &= 0x0fff;
    if (high) {
      if (on_ && handle == handle_) return;
      stop(now);
      on_ = dirty_ = true;
      handle_ = handle;
      since_ = now;
      ++streams_;
    } else if (on_ && handle == handle_) {
      stop(now);
    }
  }
  // The controller was reset or switched off, or the daemon closed its file.
  void stop(uint64_t now)
  {
    if (on_) {
      onMs_ += now - since_;
      dirty_ = true;
    }
    on_ = open_ = waiting_ = false;
    outstanding_ = 0;
    fed_ = 0;
  }

  // A packet to the controller: [header][payload], without the H4 indicator.
  void onHost(uint8_t type, const uint8_t *p, size_t n, uint64_t now)
  {
    if (!on_ || type != kH4Acl || n < 4 || (le16(p) & 0x0fff) != handle_) return;
    if (fed_ && now - fed_ < kPauseMs) feed_.add(now - fed_, now, kLateMs);
    fed_ = now;
    ++packets_;
    if (!outstanding_++) mark_ = now;
  }
  // A packet from the controller, the same way.
  void onController(uint8_t type, const uint8_t *p, size_t n, uint64_t now, const Radio &radio)
  {
    if (!on_ || type != kH4Event || n < 2 || size_t(p[1]) + 2 != n) return;
    const uint8_t *q = p + 2;
    const unsigned len = p[1];
    if (p[0] == kEvFlushOccurred && len >= 2 && (le16(q) & 0x0fff) == handle_) {
      lost(now, radio);
    } else if (p[0] == kEvDisconnected && len >= 3 && !q[0] && (le16(q + 1) & 0x0fff) == handle_) {
      stop(now);
    } else if (p[0] == kEvCompletedPackets && len >= 1 && len >= 1u + 4u * q[0]) {
      for (unsigned i = 0; i < q[0]; ++i) {
        const uint8_t *e = q + 1 + 4 * i;
        const uint32_t done = le16(e + 2);
        if ((le16(e) & 0x0fff) != handle_ || !done) continue;
        if (outstanding_) air_.add(now - mark_, now, kLateMs);
        outstanding_ -= done < outstanding_ ? done : outstanding_;
        mark_ = now;
      }
    }
  }
  // Every turn of the worker: do host bytes wait for something of ours?
  void held(bool waiting, uint64_t now)
  {
    waiting = waiting && on_;
    if (waiting && !waiting_) heldSince_ = now;
    if (!waiting && waiting_) hold_.add(now - heldSince_, now, kHoldLateMs);
    waiting_ = waiting;
  }
  // One write to the UART took so long.
  void wrote(uint64_t ms, uint64_t now) { if (on_) wire_.add(ms, now, kHoldLateMs); }

  bool on() const { return on_; }
  uint64_t lostPackets() const { return lost_; }
  // True when the line has news: at once for a stream's start and end and for a loss, each second while a stream runs.
  bool publish(uint64_t now)
  {
    if (!dirty_ && !(on_ && now - published_ >= 1000)) return false;
    dirty_ = false;
    published_ = now;
    return true;
  }

  // "LONGEST@WHEN/LATE": milliseconds, the uptime in ms, how many were late. Then the last losses, oldest first:
  // "WHEN:PACKETS in SPAN air SILENCE [scan adv ch6 leN]".
  static constexpr size_t kLine = 800;
  size_t format(char *out, size_t cap, uint64_t now) const
  {
    size_t at = 0;
    const auto put = [&](const char *fmt, auto... args) {
      if (at >= cap) return;
      const int n = snprintf(out + at, cap - at, fmt, args...);
      if (n > 0) at = at + size_t(n) < cap ? at + size_t(n) : cap - 1;
    };
    put("stream=%u streams=%u on-ms=%llu packets=%llu lost=%llu bursts=%u", on_ ? 1u : 0u, streams_,
        (unsigned long long)(onMs_ + (on_ ? now - since_ : 0)), (unsigned long long)packets_, (unsigned long long)lost_, bursts_);
    const struct { const char *name; const Longest &v; } all[] = {{"feed", feed_}, {"hold", hold_}, {"wire", wire_}, {"air", air_}};
    for (const auto &a : all)
      put(" %s=%llu@%llu/%u", a.name, (unsigned long long)a.v.ms, (unsigned long long)a.v.at, a.v.late);
    for (unsigned i = bursts_ > kBursts ? bursts_ - kBursts : 0; i < bursts_; ++i) {
      const Burst &b = burst_[i % kBursts];
      put(" | %llu:%u in %u air %u [%s%s%sle%u]", (unsigned long long)b.at, b.packets, b.span, b.silence, b.radio.scan ? "scan " : "",
          b.radio.adv ? "adv " : "", b.radio.ch6 ? "ch6 " : "", b.radio.leLinks);
    }
    return at;
  }

 private:
  static constexpr uint8_t kEvDisconnected = 0x05, kEvFlushOccurred = 0x11, kEvCompletedPackets = 0x13;
  struct Longest {
    uint64_t ms = 0, at = 0;
    uint32_t late = 0;
    void add(uint64_t length, uint64_t now, uint64_t limit)
    {
      if (length >= limit) ++late;
      if (length <= ms) return;
      ms = length;
      at = now;
    }
  };
  struct Burst {
    uint64_t at;
    uint32_t packets, span, silence;
    Radio radio;
  };
  void lost(uint64_t now, const Radio &radio)
  {
    ++lost_;
    dirty_ = true;
    const uint32_t silence = outstanding_ ? uint32_t(now - mark_) : 0;
    if (!open_ || now - lostAt_ >= kBurstMs) {
      burst_[bursts_++ % kBursts] = {now, 0, 0, 0, radio};
      open_ = true;
    }
    Burst &b = burst_[(bursts_ - 1) % kBursts];
    ++b.packets;
    b.span = uint32_t(now - b.at);
    if (silence > b.silence) b.silence = silence;
    lostAt_ = now;
  }

  bool on_ = false, open_ = false, waiting_ = false, dirty_ = false;
  uint16_t handle_ = 0;
  uint32_t streams_ = 0, outstanding_ = 0, bursts_ = 0;
  uint64_t since_ = 0, onMs_ = 0, packets_ = 0, lost_ = 0;
  uint64_t fed_ = 0, mark_ = 0, heldSince_ = 0, lostAt_ = 0, published_ = 0;
  Longest feed_, hold_, wire_, air_;
  Burst burst_[kBursts] = {};
};

} // namespace pianobt
#endif
