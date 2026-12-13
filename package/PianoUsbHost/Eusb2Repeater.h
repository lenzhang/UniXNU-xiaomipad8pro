// SPDX-License-Identifier: GPL-2.0-or-later
// Host clock forcing uses only the two force bits documented in UsbHostHw.h; the host tuning only kRepHostTune.
#pragma once
#include "UsbHostHw.h"

namespace pianousbhost {

// Bus supplies bool read(uint8_t reg, uint8_t &value) and bool write(uint8_t reg, uint8_t value).
// A failed write can still have reached the device. Keep the original bits until
// readback confirms recovery, and leave unrelated bits as found on each restore.
class Eusb2Repeater {
 public:
  // An entry of the board's host tuning as the loan's tuning found it: the register, its value as found, the board's value.
  struct Tuned {
    uint8_t reg, found, value;
    bool stored;   // the two differed: the board's value was written for the loan
  };

  bool pending() const { return restoreEnable_ || restoreValue_ || owedCount_ != 0; }

  template <class Bus> bool enter(bool enabled, Bus &bus)
  {
    if (!enabled) return true;
    if (pending() || !bus.read(kRepForceEn5, savedEnable_) || !bus.read(kRepForceVal5, savedValue_)) return false;
    // A new loan: the tuning of the last one is forgotten (nothing of it is owed: pending() read false).
    tuned_ = false;
    readCount_ = owedCount_ = 0;
    for (uint8_t &f : found_) f = 0;
    // Set the value before enabling the override.
    restoreValue_ = true;
    if (setBit(bus, kRepForceVal5, savedValue_, kRepForce19p2)) {
      restoreEnable_ = true;
      if (setBit(bus, kRepForceEn5, savedEnable_, kRepForce19p2)) return true;
    }
    restore(bus);
    return false;
  }

  // The board's host tuning (Linux's writes for piano, their order) for a loan whose clock force holds: every register is read
  // and kept as found; one that does not read the board's value gets it, and reads back. False: a read or a store failed - what
  // was stored is still owed its as-found value (restore); nothing is rolled back here.
  template <class Bus> bool tune(Bus &bus)
  {
    if (tuned_) return false;   // no second pass during a loan: it would keep the tuned values as "found"
    tuned_ = true;
    for (unsigned i = 0; i < kRepHostTuneCount; ++i) {
      const RepTune &t = kRepHostTune[i];
      if (!bus.read(t.reg, found_[i])) return false;
      ++readCount_;
      if (found_[i] == t.value) continue;
      owed_[owedCount_++] = uint8_t(i);   // owed from the first store on: a failed write can still have reached the device
      uint8_t actual = 0;
      if (!bus.write(t.reg, t.value)) return false;
      if (!bus.read(t.reg, actual)) return false;
      if (actual != t.value) {
        if (!bus.write(t.reg, t.value) || !bus.read(t.reg, actual) || actual != t.value) return false;
      }
    }
    return true;
  }

  // The tuning back first (the last stored register first), then the clock force as before. A tuning register that never reads
  // its as-found value however often it is written is retried once per restore and reported (false: still owed).
  template <class Bus> bool restore(Bus &bus)
  {
    while (owedCount_) {
      const unsigned i = owed_[owedCount_ - 1];
      const uint8_t reg = kRepHostTune[i].reg;
      uint8_t current = 0;
      if (!bus.read(reg, current)) return false;
      if (current == found_[i]) {
        --owedCount_;
        continue;
      }
      if (!bus.write(reg, found_[i])) return false;
      if (!bus.read(reg, current)) return false;
      if (current != found_[i]) {
        if (!bus.write(reg, found_[i]) || !bus.read(reg, current) || current != found_[i]) return false;
      }
      --owedCount_;
    }
    if (restoreEnable_) {
      if (!restoreBit(bus, kRepForceEn5, savedEnable_)) return false;
      restoreEnable_ = false;
    }
    if (restoreValue_) {
      if (!restoreBit(bus, kRepForceVal5, savedValue_)) return false;
      restoreValue_ = false;
    }
    return true;
  }

  unsigned readCount() const { return readCount_; }
  Tuned tuned(unsigned i) const
  {
    return {kRepHostTune[i].reg, found_[i], kRepHostTune[i].value, found_[i] != kRepHostTune[i].value};
  }

 private:
  template <class Bus> static bool setBit(Bus &bus, uint8_t reg, uint8_t before, uint8_t bit)
  {
    const uint8_t after = uint8_t((before & ~kRepForce19p2) | (bit & kRepForce19p2));
    if (after == before) return true;
    uint8_t actual = 0;
    return bus.write(reg, after) && bus.read(reg, actual) && ((actual ^ after) & kRepForce19p2) == 0;
  }

  template <class Bus> static bool restoreBit(Bus &bus, uint8_t reg, uint8_t saved)
  {
    uint8_t current = 0;
    return bus.read(reg, current) && setBit(bus, reg, current, saved);
  }

  uint8_t savedEnable_ = 0, savedValue_ = 0;
  bool restoreEnable_ = false, restoreValue_ = false;
  uint8_t found_[kRepHostTuneCount] = {};   // by table entry, as read
  uint8_t owed_[kRepHostTuneCount] = {};    // table entries owed their as-found value, in the order they were stored
  unsigned owedCount_ = 0, readCount_ = 0;
  bool tuned_ = false;
};

} // namespace pianousbhost
