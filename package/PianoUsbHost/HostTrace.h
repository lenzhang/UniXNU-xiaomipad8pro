// SPDX-License-Identifier: BSD-2-Clause-Patent
// The host hand-off's steps and their times, for the registry once the loan ends: the boot's log has lost the loan's first lines by
// then, and the debug console is gone during it. Portable: tests/host_trace_host.cpp.
//
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos, e173eb2bedf88f48fb4c43db21fcde1a5a59e062 and
// f6e9cf7e7517afabab57434740c3f44cd9fb5a1e, as it stands at 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
// drivers/soc/usb/host/Sm8750UsbHost/HostTrace.h. The donor also keeps the step in four PMIC SDAM2 bytes across a reset; which SDAM
// bytes of this board nothing else writes is not known, so that half is not here. A halt during a session is in PianoHaltTrace's
// words (PH_USBHOST) and a panic in the pstore console.
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifndef KERNEL
#include <stdio.h>
#endif

namespace pianousbhost {
namespace trace {

enum Step : uint8_t {
  kIdle = 0,
  kBegin = 1,         // the host role decided and the shared SMMU domain verified: the loan begins
  kRelease = 2,       // PianoDwc3 asked to release: the gadget halted
  kReleased = 3,      // the controller free
  kSwitch = 4,        // the DWC3 host switch: GDSC and clocks re-read on, glue override, soft resets, PRTCAPDIR
  kApple = 5,         // Apple's xHCI starting on the nub
  kAppleUp = 6,       // Apple's xHCI running with its root ports powered
  kPortConnect = 7,   // a root port reads a device connected (sampled from Apple's start on)
  kPortReset = 8,     // a root port in reset
  kPortEnabled = 9,   // a root port enabled after its reset
  kDevice = 10,       // a USB device enumerated
  kReturn = 11,       // the loan ending: Apple's stop, then device mode
};

inline const char *stepName(uint8_t step)
{
  static const char *const names[] = {
      "idle", "loan begun", "gadget release asked", "controller released", "DWC3 host switch",
      "Apple xHCI starting", "Apple xHCI running", "root port connected", "root port in reset", "root port enabled",
      "device enumerated", "loan returning",
  };
  return step < sizeof names / sizeof names[0] ? names[step] : "?";
}

struct Trace {
  static constexpr uint32_t kNotReached = 0xffffffffu;
  uint8_t step = kIdle;
  unsigned loans = 0;
  uint64_t beginMs = 0;
  uint32_t reachedMs[kReturn + 1];   // this loan's first arrival at each step, ms after the begin (kept after the end)

  void begin(uint64_t now)
  {
    ++loans;
    beginMs = now;
    for (uint32_t &t : reachedMs) t = kNotReached;
    reach(kBegin, now);
  }
  // Steps only move forward within a loan, except the return.
  void advance(Step s, uint64_t now)
  {
    if (step == kIdle || (s <= step && s != kReturn)) return;
    reach(s, now);
  }
  // The controller is back in device mode.
  void end() { step = kIdle; }

 private:
  void reach(Step s, uint64_t now)
  {
    if (reachedMs[s] == kNotReached) reachedMs[s] = uint32_t(now - beginMs);
    step = s;
  }
};

// The last loan as one line: "loan N: step +seconds, ..." in step order.
inline size_t loanLine(char *buf, size_t size, const Trace &w)
{
  if (!size) return 0;
  size_t n = 0;
  const auto put = [&](int c) { if (c > 0) n = n + size_t(c) < size ? n + size_t(c) : size - 1; };
  buf[0] = 0;
  put(snprintf(buf, size, "loan %u:", w.loans));
  for (unsigned s = kBegin; s <= kReturn && n + 1 < size; ++s) {
    const uint32_t t = w.reachedMs[s];
    if (t != Trace::kNotReached)
      put(snprintf(buf + n, size - n, " %u %s +%u.%u s,", s, stepName(uint8_t(s)), t / 1000, t % 1000 / 100));
  }
  if (n && buf[n - 1] == ',') buf[--n] = 0;
  return n;
}

}  // namespace trace
}  // namespace pianousbhost
