// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos drivers/soc/display/NativeGopDisplay/NativeGopDisplay.cpp (countShown, the display's ring and
// its points) at 8ba1bacd308cd8c9f370867ffa0f331450a854c4; tooling/benchmarks/FRAME-TRACE.UPSTREAM. For UniXNU-piano: the panel's
// pointer has a plane and commits of its own, so its updates are counted where the plane takes them, apart from the frames.
//
// What a display showed, and the display's points of the frame timeline (../include/PianoFrameTrace.h: machdep.piano_trace_display, off
// by default). The panel alone writes the ring; every display keeps its own counts (the registry's frames-shown and pointer-updates).
#pragma once
#include "../include/PianoFrameTrace.h"
#include <stdint.h>

namespace goptrace {

// One count per content, however often it is offered, retried or shown again; a refresh shows the content before it. Used by the copy
// thread alone.
class Shown {
  uint64_t fContent = 0;
  bool fFrame = false, fPointer = false;           // not on the display yet
  bool fPlane = false, fPlaneWithFrame = false;    // the pointer's plane took a change in this job
public:
  enum : uint32_t {kLatched = 1, kNewFrame = 2, kPointer = 4, kFlushed = 8};   // kPianoTraceShown's b
  uint64_t frames = 0, flipped = 0, copied = 0, pointers = 0;

  // The copy thread takes a job, or tries it again.
  void begin(uint64_t serial, bool refresh)
  {
    if (!refresh) fContent = serial;
    fPlane = fPlaneWithFrame = false;
  }
  uint32_t content() const { return uint32_t(fContent); }

  // The pointer's plane took a change: with the job's frame (settled tells both), or alone: the answer is Shown's b. A position is
  // flushed without waiting for its latch.
  uint32_t plane(bool withFrame, bool latched)
  {
    fPlane = true;
    if (withFrame) {
      fPlaneWithFrame = true;
      return 0;
    }
    ++pointers;
    return kPointer | (latched ? kLatched : kFlushed);
  }

  // The job is over. drawn: its picture is on the display, by a latched flip or a finished copy. Shown's b; 0: nothing new.
  uint32_t settled(bool full, bool refresh, bool pointerChanged, bool drawn, bool latched)
  {
    if (!refresh) {
      fFrame |= full;
      fPointer |= pointerChanged;
    }
    if (fPlane) fPointer = fPlaneWithFrame;
    fPlane = fPlaneWithFrame = false;
    if (!drawn || (!fFrame && !fPointer)) return 0;
    const uint32_t bits = (latched ? kLatched : 0u) | (fFrame ? kNewFrame : 0u) | (fPointer ? kPointer : 0u);
    if (fFrame) {
      ++frames;
      ++(latched ? flipped : copied);
    }
    if (fPointer) ++pointers;
    fFrame = fPointer = false;
    return bits;
  }
};

}  // namespace goptrace

#if defined(KERNEL) && defined(__cplusplus)
extern PianoTraceRing gPianoTraceDisplay;       // NativeGopDisplay.cpp
#define GOP_TRACE(panel, kind, a, b, c)                                                  \
  do {                                                                                   \
    if (pianoTraceOn(&gPianoTraceDisplay) && (panel))                                    \
      pianoTraceSlow(&gPianoTraceDisplay, (kind), (a), (b), (c));                        \
  } while (0)
#define GOP_TRACE_AT(panel, time, kind, a, b, c)                                         \
  do {                                                                                   \
    if (pianoTraceOn(&gPianoTraceDisplay) && (panel))                                    \
      pianoTraceSlow(&gPianoTraceDisplay, (kind), (a), (b), (c), (time));                \
  } while (0)
#else   // the host tests
namespace goptrace {
inline void (*sink)(uint64_t time, uint32_t kind, uint32_t a, uint32_t b, uint32_t c) = nullptr;   // time 0: now
}
#define GOP_TRACE_AT(panel, time, kind, a, b, c)                                         \
  do {                                                                                   \
    if (goptrace::sink && (panel)) goptrace::sink((time), (kind), (a), (b), (c));        \
  } while (0)
#define GOP_TRACE(panel, kind, a, b, c) GOP_TRACE_AT(panel, 0, kind, a, b, c)
#endif
