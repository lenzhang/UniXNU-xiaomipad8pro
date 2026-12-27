// SPDX-License-Identifier: GPL-2.0-or-later
// piano's three physical keys, read from the PMICs (the local bring-up notes, touch-native-plan.md section 3; the same registers
// as piano-uefi's KeypadDeviceLib, on which the UniXNU menu runs at EL1 on this tablet):
//   power  PMK8550 PON, SID 0 base 0x1300 (PPID 0x013), INT_RT_STS 0x10 bit 7 (KPDPWR), active high; Ubuntu's pon_pwrkey
//          DT route is IRQ_TYPE_EDGE_BOTH, so this read observes the same press/release state without changing the PMIC latch.
//   vol-   the same register, bit 6 (RESIN), active high
//   vol+   PM8550 GPIO6, SID 1 base 0x8D00 (PPID 0x18D), INT_RT_STS 0x10 bit 0, active low
// Both electrical edges wake the worker. The levels above alone decide HID polarity.
#ifndef PIANO_INPUT_BUTTONS_H
#define PIANO_INPUT_BUTTONS_H
#include <stdint.h>
#include "HidReports.h"
#include "Sm8750PmicIrq.h"

#include "../common/PianoIrq.h"

namespace pianoinput {
using sm8750pmic::accEntry;

constexpr uint16_t kPonPpid = 0x013, kVolUpGpioPpid = 0x18d;
constexpr uint8_t kRegType = 0x04, kRegSubtype = 0x05, kRegRtStatus = 0x10, kRegGpioMode = 0x40, kRegGpioEnable = 0x46;
// The peripherals' interrupt block, surveyed at start. The worker arms both key edges and acknowledges LATCHED_STS.
constexpr uint8_t kRegIntSetType = 0x11, kRegIntPolarityHigh = 0x12, kRegIntPolarityLow = 0x13, kRegIntEnable = 0x15,
                  kRegIntLatched = 0x18, kRegIntPending = 0x19;
constexpr uint8_t kRegIntClear = 0x14;   // LATCHED_CLR, also used by Linux qpnpint_irq_ack.
constexpr uint8_t kPonPower = 0x80, kPonVolumeDown = 0x40, kGpioLevel = 0x01;
constexpr uint32_t kPollMs = 10, kDebounceMs = 32;
// Level polling when the summary is unavailable (ErhaiButtons).
constexpr uint32_t kIdlePollMs = 40;

// The keys held in one sample, as the bits of the buttons report.
inline uint8_t decodeKeys(uint8_t pon, uint8_t gpio)
{
  return uint8_t(((pon & kPonPower) ? kKeyPower : 0) | ((pon & kPonVolumeDown) ? kKeyVolumeDown : 0) |
                 ((gpio & kGpioLevel) ? 0 : kKeyVolumeUp));
}

// A key changes state after its new state has been read for kDebounceMs. An unreadable key is released after a sustained fault
// so HID cannot get stuck. A fault-induced release cannot rearm a key. A key held at start or resume is ignored
// until it has been observed up.
class Debounce {
 public:
  // Returns the keys to report as down after the sample taken at `ms` (milliseconds, any origin).
  uint8_t update(bool valid, uint8_t keys, uint64_t ms)
  {
    return updateKeys(valid ? kKeysAll : 0, keys, ms);
  }
  uint8_t updateKeys(uint8_t validKeys, uint8_t keys, uint64_t ms)
  {
    uint8_t down = 0;
    for (unsigned i = 0; i < sizeof kBits; ++i) {
      Key &k = state_[i];
      const bool valid = validKeys & kBits[i];
      const bool power = kBits[i] == kKeyPower;
      const bool pressed = valid && (keys & kBits[i]);
      if (power && valid && resume_) {
        // The kernel has already waited for the wake press's release. A first good
        // up sample can arm the next press immediately; held at resume stays ignored.
        k.armed = !pressed;
        resume_ = false;
      }
      if (!k.primed || pressed != k.candidate || ms < k.since) {
        k.candidate = pressed;
        k.since = ms;
        k.primed = true;
      } else if (ms - k.since >= kDebounceMs) {
        // After a synthetic release, wait for real up before allowing another press. A volume key already
        // known up before an outage can still report its next press. Power is always disarmed on sustained loss.
        if (!pressed && (valid || k.stable || power)) k.armed = valid;
        k.stable = pressed;
        k.settled = true;
      }
      if (k.stable && k.armed) down |= kBits[i];
    }
    return down;
  }
  // Do not round a 32 ms confirmation up to the next 10 ms tick.
  uint32_t nextSample(uint64_t now, uint32_t limit) const
  {
    for (const Key &k : state_) {
      if (!k.primed || (k.settled && k.candidate == k.stable) || now < k.since) continue;
      const uint64_t elapsed = now - k.since;
      if (elapsed < kDebounceMs && kDebounceMs - elapsed < limit) limit = uint32_t(kDebounceMs - elapsed);
    }
    return limit;
  }
  void resetAfterSleep()
  {
    *this = Debounce();
    resume_ = true;
  }
  // A key reads down, is held down, or a change is being debounced: poll fast.
  bool busy() const
  {
    for (const Key &k : state_)
      if (k.candidate || k.stable || !k.settled) return true;
    return false;
  }

 private:
  static constexpr uint8_t kBits[] = {kKeyPower, kKeyVolumeUp, kKeyVolumeDown};
  struct Key {
    bool candidate = false, stable = false, armed = false, primed = false, settled = false;
    uint64_t since = 0;
  };
  Key state_[sizeof kBits];
  bool resume_ = false;
};

// ------------------------------------------------------------------- the PMIC peripheral interrupt
// The keys' interrupts reach the CPU through the SPMI arbiter's summary line (PDC pin 1 -> SPI 746, level high; docs/power-irq.md
// 2.4, Linux pm8941_pwrkey_probe): the arbiter accumulates each APID's periph interrupts in its owner
// channel page (chnls 0x0c500000 + 0x1000 * APID) at these offsets, the summary asserts while any enabled accumulator word is set,
// and the entry clears the word (the line drops). Pure parts host-tested with buttons_host.cpp.
constexpr uint8_t kAccKeys[] = {kPonPower | kPonVolumeDown, kGpioLevel};
// Zero selects Waiter's untimed overload. While a key is held or work
// remains, keep the donor's sample cadence. Failed proof uses level reads.
constexpr uint32_t nextSampleMs(bool busy, bool again, bool interrupt)
{
  return busy || again ? kPollMs : interrupt ? 0 : kIdlePollMs;
}
// Never let a level summary continuously retrigger, even if every entry
// carries key bits. This bound is independent of ArmCpu's stray IRQ guard.
struct SummaryWindow {
  uint64_t start = 0;
  unsigned entries = 0;
  bool admit(uint64_t now)
  {
    if (!entries || now - start >= kPollMs) {
      start = now;
      entries = 0;
    }
    return ++entries <= 8;
  }
};

}  // namespace pianoinput
#endif
