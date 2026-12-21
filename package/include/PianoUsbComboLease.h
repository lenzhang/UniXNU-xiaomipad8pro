// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

// DP2 pins an initialized, same-orientation USB3 route. The USB owner reserves
// it before bring-up and marks it changing before waiting for DP to release it.
// DP4 excludes USB3. Its PIPE lock also excludes a USB2 host when DP must change
// the inherited PIPE selection. Otherwise UTMI host and DP4 can run together.
class PianoUsbComboLease {
 public:
  static constexpr uint32_t kUsb3Mask = 3, kDp = 4, kUsb2Host = 8;

  bool claimUsb3(bool flipped)
  {
    return update(kUsb3Mask | kDp | kUsb2Host, 0, usb(flipped) | kUsb3Changing, kUsb3Request);
  }
  bool publishUsb3(bool flipped) { return update(kUsb3Mask | kBorrowed, usb(flipped), 0, kUsb3Changing); }
  bool retireUsb3(bool flipped)
  {
    if (!update(kUsb3Mask | kBorrowed, usb(flipped), kUsb3Changing)) return false;
    return !(word() & kDp);
  }
  bool releaseUsb3(bool flipped) { return update(kUsb3Mask | kDp, usb(flipped), 0, usb(flipped) | kUsb3Changing); }
  bool fallbackToUsb2(bool flipped)
  {
    return update(kUsb3Mask | kDp | kUsb2Host | kUsb3Changing, usb(flipped) | kUsb3Changing,
                  kUsb2Host, usb(flipped) | kUsb3Changing);
  }
  bool usb3Changing() const { return word() & kUsb3Changing; }

  // The host worker publishes after the controller return and lease release.
  // DP samples this on its existing policy wake, even after route retries end.
  void hostReturned() { __atomic_add_fetch(&hostReturns_, 1u, __ATOMIC_RELEASE); }
  uint32_t hostReturns() const { return __atomic_load_n(&hostReturns_, __ATOMIC_ACQUIRE); }

  bool claimDp(bool shareUsb3, bool flipped)
  {
    // DP4: no USB3 route and no DP. DP2 sharing: exactly this orientation's USB3 route and no DP.
    return update(kUsb3Mask | kDp | kUsb3Changing, shareUsb3 ? usb(flipped) : 0, kDp);
  }

  bool borrowUsb3ForDp(bool flipped)
  {
    return update(kUsb3Mask | kDp | kUsb2Host | kUsb3Request, 0, usb(flipped) | kDp | kBorrowed);
  }
  // A live USB loan must finish its PIPE initialization before DP2 can share
  // it. If DP was using the firmware route, reserve the next claim while it
  // drains. DP releases its borrow before any USB hardware changes.
  bool requestBorrowedUsb3()
  {
    return update(kDp | kBorrowed, kDp | kBorrowed, kUsb3Request | kUsb3Changing) || (word() & kUsb3Request);
  }
  void cancelUsb3Request()
  {
    update(kUsb3Request, kUsb3Request, 0, kUsb3Request | kUsb3Changing);
  }
  void releaseDp(bool returnBorrowedUsb3 = false)
  {
    if (returnBorrowedUsb3) update(kDp | kBorrowed, kDp | kBorrowed, 0, kDp | kDpPipe | kBorrowed | kUsb3Mask);
    else __atomic_fetch_and(&state_, ~(kDp | kDpPipe), __ATOMIC_RELEASE);
  }

  bool lockDpPipe() { return update(kDp | kUsb2Host, kDp, kDpPipe); }

  // The USB2 host's bit: refused while a USB3 route exists or another loan holds it.
  bool claimUsb2Host() { return update(kUsb3Mask | kUsb2Host | kDpPipe | kUsb3Request, 0, kUsb2Host); }
  void releaseUsb2Host() { __atomic_fetch_and(&state_, ~kUsb2Host, __ATOMIC_RELEASE); }
  bool usb2HostHeld() const { return word() & kUsb2Host; }
  uint32_t word() const { return __atomic_load_n(&state_, __ATOMIC_ACQUIRE); }

 private:
  static constexpr uint32_t kUsb3Changing = 16, kDpPipe = 32, kBorrowed = 64, kUsb3Request = 128;
  static constexpr uint32_t usb(bool flipped) { return flipped ? 2 : 1; }
  // Compare the bits in mask with expected; on a match set the bits in add (and clear those in remove). Bits outside mask are kept.
  bool update(uint32_t mask, uint32_t expected, uint32_t add, uint32_t remove = 0)
  {
    uint32_t now = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
    for (;;) {
      if ((now & mask) != expected) return false;
      const uint32_t want = (now & ~remove) | add;
      if (__atomic_compare_exchange_n(&state_, &now, want, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
    }
  }

  uint32_t state_ = 0;
  uint32_t hostReturns_ = 0;
};

// Defined by PianoPower, with one boot-lifetime instance for the board port.
// The owner retains its USB3 claim while the firmware/driver owns QMP.
extern "C" PianoUsbComboLease piano_usbc_combo_lease;
