// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>
// The kernel has its snprintf from libkern, which the driver includes first.
#ifndef KERNEL
#include <stdio.h>
#endif

namespace pianowifi {

// When this radio last left its channel for a scan, and when it was on the 2.4 GHz band, which Bluetooth shares (W-638). Read
// beside machdep.piano_bt_audio_link: the same clock, the uptime in ms. Times and bands only, no network.
struct WifiScanLog {
  static constexpr unsigned kKept = 8;
  struct Scan {
    uint64_t began, ended;     // 0: no end was reported
    uint64_t low, lowLast;     // the first and the last visit to a 2.4 GHz channel; 0: none
  };
  uint32_t count = 0;
  bool running = false;
  Scan scans[kKept] = {};

  void begin(uint64_t now)
  {
    scans[count++ % kKept] = {now, 0, 0, 0};
    running = true;
  }
  void visit(uint64_t now, uint32_t freq)
  {
    if (!running || freq < 2400 || freq > 2500) return;
    Scan &s = scans[(count - 1) % kKept];
    if (!s.low) s.low = now;
    s.lowLast = now;
  }
  void end(uint64_t now)
  {
    if (!running) return;
    scans[(count - 1) % kKept].ended = now;
    running = false;
  }

  // "scans=N | BEGAN+LENGTH 2g FIRST+SPAN", oldest first; "+?" when the radio reported no end.
  static constexpr size_t kLine = 640;
  size_t format(char *out, size_t cap, uint64_t now) const
  {
    size_t at = 0;
    const auto put = [&](const char *fmt, auto... args) {
      if (at >= cap) return;
      const int n = snprintf(out + at, cap - at, fmt, args...);
      if (n > 0) at = at + size_t(n) < cap ? at + size_t(n) : cap - 1;
    };
    put("now-ms=%llu scans=%u running=%u", (unsigned long long)now, count, running ? 1u : 0u);
    for (uint32_t i = count > kKept ? count - kKept : 0; i < count; ++i) {
      const Scan &s = scans[i % kKept];
      put(" | %llu+", (unsigned long long)s.began);
      if (s.ended) put("%llu", (unsigned long long)(s.ended - s.began));
      else put("%s", "?");
      if (s.low) put(" 2g %llu+%llu", (unsigned long long)s.low, (unsigned long long)(s.lowLast - s.low));
    }
    return at;
  }
};

} // namespace pianowifi
