// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos drivers/board/erhai/touch/Nt36536.cpp (playInject's move_abs) at
// 8ba1bacd308cd8c9f370867ffa0f331450a854c4; tooling/benchmarks/FRAME-TRACE.UPSTREAM. For UniXNU-piano: the pen is a place of its own.
//
// When an injected script (TouchInject.h) first moved: just before the first frame whose contacts are elsewhere than in the script's first
// frame goes to HID. piano-bench touchlat measures from there to the display (the status's move_abs=; 0: nothing moved).
#ifndef PIANO_TOUCH_INJECT_MOVE_H
#define PIANO_TOUCH_INJECT_MOVE_H
#include "TouchInject.h"

namespace pianotouch {

class InjectMove {
  struct Place {int32_t x, y;} first_[kInjectMaxContacts + 1];
  unsigned count_ = 0;
  bool began_ = false;
public:
  uint64_t at = 0;
  // Every frame of the script before it is handed on, with the clock to note the move's time by. pen: where it is, null without one.
  template <class Pen, class Clock> void frame(const MatrixPoint *pts, unsigned n, const Pen *pen, Clock clock)
  {
    if (at) return;
    const unsigned count = n + (pen ? 1 : 0);
    bool moved = false;
    for (unsigned i = 0; i < count; ++i) {
      const Place here = i < n ? Place{pts[i].x, pts[i].y} : Place{pen->x, pen->y};
      if (!began_) first_[i] = here;
      else if (count == count_ && (here.x != first_[i].x || here.y != first_[i].y)) moved = true;
    }
    if (!began_) count_ = count;
    began_ = true;
    if (moved) at = clock();
  }
};

}  // namespace pianotouch
#endif
