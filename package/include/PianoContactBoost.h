// SPDX-License-Identifier: GPL-2.0-or-later
// When the contacts of a touch surface ask for the capped GPU floor (PianoGpuBoost.h piano_gpu_contact_begin, 607 MHz for 120 ms):
//   - the first contact on an empty surface always does, at once: it also wakes a sleeping GX before the first frame needs it;
//   - what the user does after that renews it: a movement, a lift, another finger, a button. At most one request per kRefreshMs,
//     which is shorter than the hold, so a drag or a scroll keeps the floor however little each of its frames costs the GPU, and a
//     drag that starts after a pause gets it back;
//   - a finger that rests asks for nothing. The movement is measured from where the contact last counted (PianoHidActivity.h
//     ContactActivity), so slow motion adds up and the sensor's wobble does not.
// No lock, no allocation, no clock of its own: the device's one delivery thread (or its lock) serialises the calls. Whether the panel,
// the sleep state and the ceilings allow the request is PianoA830's to say. Host tests: tests/contact_boost_host.cpp.
#ifndef PIANO_CONTACT_BOOST_H
#define PIANO_CONTACT_BOOST_H

#include <stdint.h>
#include "PianoHidActivity.h"

namespace pianogpuboost {

template <unsigned Contacts>
class ContactBoost {
 public:
  static constexpr uint64_t kRefreshMs = 64;

  // One frame of the surface: c[0..n) the accepted contacts down in it; moveX and moveY: how far one goes before it counts (the
  // contacts' units); acted: something else the user did (a button). True: ask for the floor now.
  bool frame(const pianohid::ActivityContact *c, unsigned n, int32_t moveX, int32_t moveY, uint64_t nowMs, bool acted = false)
  {
    const bool first = !down_ && n;
    down_ = n != 0;
    bool asked = false;
    const auto ask = [&] {
      if (!first && nowMs - lastMs_ < kRefreshMs) return false;
      lastMs_ = nowMs;
      return asked = true;
    };
    contacts_.user(c, n, moveX, moveY, ask);
    if (acted && !asked) ask();
    return asked;
  }
  // The driver ended the contacts (a cancel, a mute, a release): nobody did anything, and the next contact is a first one.
  void ended()
  {
    contacts_.driver();
    down_ = false;
  }

 private:
  pianohid::ContactActivity<Contacts> contacts_;
  uint64_t lastMs_ = 0;
  bool down_ = false;
};

}  // namespace pianogpuboost

#endif  // PIANO_CONTACT_BOOST_H
