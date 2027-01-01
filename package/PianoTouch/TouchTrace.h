// SPDX-License-Identifier: BSD-2-Clause-Patent
// The last frames of the first finger on the glass, for machdep.piano_touch_trace (root alone may read it: positions on an on-screen
// keyboard spell what is typed): where its contact is and was decoded, its pressure, and the nodes around its peak as the decoder saw
// them, so that a recording can be decoded again on a Mac. tooling/native/piano-touch-press reads it. The frame thread writes, a
// sysctl reads; an entry written meanwhile is left out. New for piano (W-551); tests/touch_press_host.cpp runs it.
#ifndef PIANO_TOUCH_TRACE_H
#define PIANO_TOUCH_TRACE_H
#include <stdint.h>
#include "TouchMatrix.h"
#include "TouchTrack.h"

namespace pianotouch {

constexpr uint32_t kTraceFrames = 32;   // a quarter of a second
constexpr int32_t kTraceHalf = 4, kTraceSide = 2 * kTraceHalf + 1;

struct TraceEntry {
  uint32_t frame;                // 1.. ; 0: being written
  uint32_t ms;
  int32_t x, y, rawX, rawY;      // panel pixels: reported, decoded
  int32_t peak, load;
  uint16_t area;
  uint8_t id, still, row, col;   // the peak's node
  int16_t node[kTraceSide * kTraceSide];   // the signal around it, row by row; 0 off the glass and for an injected finger
};
struct ContactTrace {
  TraceEntry e[kTraceFrames];
  uint32_t frames;
};

// After trackerUpdate. m: the decoder whose frame it was; null for injected points.
inline void traceFrame(ContactTrace &t, const Tracker &tr, const Matrix *m, uint64_t now)
{
  const Track *k = nullptr;
  for (const Track &c : tr.t)
    if (c.state == TrackState::active && c.matched && !c.palm && (!k || c.downMs < k->downMs)) k = &c;
  if (!k) return;
  const uint32_t frame = t.frames + 1;
  TraceEntry &e = t.e[frame % kTraceFrames];
  __atomic_store_n(&e.frame, 0u, __ATOMIC_RELEASE);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  e.ms = uint32_t(now);
  e.x = k->x;
  e.y = k->y;
  e.rawX = k->rawX;
  e.rawY = k->rawY;
  e.peak = k->peak;
  e.load = 0;
  e.area = k->area;
  e.id = k->id;
  e.still = tr.hold[k - tr.t].still;
  e.row = e.col = 0;
  for (int16_t &v : e.node) v = 0;
  for (uint32_t i = 0; m && i < m->pointCount; ++i) {
    const MatrixPoint &p = m->points[i];
    if (p.x != k->rawX || p.y != k->rawY) continue;
    e.load = p.load;
    e.row = uint8_t(p.row);
    e.col = uint8_t(p.col);
    for (int32_t r = -kTraceHalf, n = 0; r <= kTraceHalf; ++r)
      for (int32_t c = -kTraceHalf; c <= kTraceHalf; ++c, ++n) {
        const int32_t rr = p.row + r, cc = p.col + c;
        if (rr < 0 || cc < 0 || rr >= int32_t(m->rows) || cc >= int32_t(m->cols)) continue;
        const int32_t v = m->delta[rr * int32_t(m->cols) + cc];
        e.node[n] = int16_t(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
      }
    break;
  }
  __atomic_store_n(&e.frame, frame, __ATOMIC_RELEASE);
  __atomic_store_n(&t.frames, frame, __ATOMIC_RELEASE);
}

// Entry `back` frames before the last one, into out; false when there is none or it is being written.
inline bool traceRead(const ContactTrace &t, uint32_t back, TraceEntry &out)
{
  const uint32_t last = __atomic_load_n(&t.frames, __ATOMIC_ACQUIRE);
  if (back >= kTraceFrames || back >= last) return false;
  const uint32_t frame = last - back;
  const TraceEntry &e = t.e[frame % kTraceFrames];
  if (__atomic_load_n(&e.frame, __ATOMIC_ACQUIRE) != frame) return false;
  out = e;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  return __atomic_load_n(&e.frame, __ATOMIC_ACQUIRE) == frame;
}

}  // namespace pianotouch
#endif
