// SPDX-License-Identifier: BSD-2-Clause-Patent
// Touchpad reports for a test without a hand or a cover: a script written by root to machdep.piano_keyboard_touch_inject, which exists
// only with piano-keyboard-hall-sim=1 (HallSim.h: a test's cover), played by the serving thread as WN8030 reports 0x19, so that the
// pointer, the multitouch route and both HID devices run as for fingers. The text is PianoTouch's (TouchInject.h: "MS:x,y;x,y ..."); the
// pad's 0..3199 by 0..2135 are the panel's numbers too. At most three fingers, no pen; the script's end lifts everything.
// Portable: tests/cover_mt_host.cpp plays scripts through the same code.
#ifndef PIANO_KEYBOARD_COVER_INJECT_H
#define PIANO_KEYBOARD_COVER_INJECT_H
#include "Wn8030Piano.h"
#include "../PianoTouch/TouchInject.h"

namespace pianokeyboard {
constexpr uint32_t kInjectFrameMs = 8;   // the pad's own pace (Wn8030Piano.h MtFrameClock)

// 0, or the 1-based position of the first error.
inline unsigned coverInjectParse(const char *text, unsigned length, pianotouch::InjectScript &out)
{
  if (const unsigned error = pianotouch::injectParse(text, length, out)) return error;
  for (unsigned k = 0; k < out.count; ++k) {
    if (out.s[k].n > kFingers) return 1;
    for (unsigned i = 0; i < out.s[k].n; ++i)
      if (out.s[k].c[i].pen) return 1;
  }
  return 0;
}

// The report at t ms from the script's start; no finger from its end on.
inline void coverInjectReport(const pianotouch::InjectScript &script, uint32_t t, uint8_t out[kTouchpadBytes])
{
  for (unsigned i = 0; i < kTouchpadBytes; ++i) out[i] = 0;
  out[0] = kIdTouchpad;
  pianotouch::MatrixPoint at[pianotouch::kInjectMaxContacts];
  pianotouch::InjectPen pen;
  const unsigned n = t < script.totalMs ? pianotouch::injectAt(script, t, 0, at, pen) : 0;
  for (unsigned i = 0; i < n && i < kFingers; ++i) {
    uint8_t *slot = out + 2 + 8 * i;
    slot[0] = 7;   // tip, in range, confidence
    slot[1] = uint8_t(i + 1);
    putLe16(slot + 4, uint16_t(at[i].x));
    putLe16(slot + 6, uint16_t(at[i].y));
  }
  out[kTouchpadBytes - 1] = uint8_t(n);
}
}  // namespace pianokeyboard
#endif
