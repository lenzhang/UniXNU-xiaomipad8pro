# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the driver's burst votes with a recording thermal service and timer."""
import os
from pathlib import Path
import subprocess
import sys

video = Path(__file__).resolve().parents[1]
out = Path(sys.argv[1])
source = (video / 'PianoVideo.cpp').read_text()
unit = out / 'burst_host.cpp'
unit.write_text(r'''
#include <cassert>
#include <initializer_list>
#include <cstdio>
#include <cstring>
#include <utility>
#include "VideoBurst.h"
using namespace pianovideo;
struct NativeOp { NativeOp() {} };
using thread_call_t = int;
using thread_call_param_t = void *;
constexpr int kMicrosecondScale = 1000, kIOReturnSuccess = 0;
uint64_t tick, alarmUs;
uint64_t nowUs() { return tick; }
void clock_interval_to_deadline(unsigned us, int scale, uint64_t *at) {
  assert(us && us <= VideoBurst::kHoldUs && scale == kMicrosecondScale);
  *at = tick + us;
}
void thread_call_cancel(int call) { assert(call); alarmUs = 0; }
void thread_call_enter_delayed(int call, uint64_t at) { assert(call); alarmUs = at; }
bool gSystemSleeping;
struct Core {
  struct { ThermalDie thermalDie = ThermalDie::normal; bool thermalSkinLimited = false, thermalSkinValid = true; int opp = 0, thermalCap = -1; } pst;
  bool coreFault = false, quarantineReason = false, firstHfi = true, powered = true;
  bool domainPowerReady() { return powered; }
  struct {
    unsigned opp = 0;
    int setOpp(unsigned to, unsigned, uint64_t, const ThermalCap &) {
      extern void clockMoves(bool up);
      if (to != opp) clockMoves(to > opp);
      opp = to;
      return 0;
    }
  } power;
} gBringup;
struct ClockLoad { unsigned sessions = 0; uint64_t hz = 0; uint32_t kbps = 0; } load;
ClockLoad coreLoad() { return load; }
ThermalCap thermalCapNow() { return {}; }
uint64_t gVideoClockThermalEvals;
unsigned gVideoClockWanted;
void videoClockThermalActive(bool);
struct Thermal {
  bool raised = false;
  unsigned calls = 0;
  int callPlatformFunction(const char *name, bool wait, void *value, void *, void *, void *) {
    assert(!strcmp(name, "piano-video-boost") && !wait && raised != bool(value));
    raised = value;
    ++calls;
    return 0;
  }
} thermal, *gThermalService = &thermal;
uint64_t gVideoMemKbps = 1608000;
uint32_t ddr = gVideoMemKbps, gVideoDdrHeld = ddr;
void clockMoves(bool up) { assert(up ? ddr >= load.kbps : ddr > load.kbps); }
bool ddrReady = true;
unsigned votes, retries;
void videoClockThermalKick(bool delayed) { assert(delayed); ++retries; }
bool videoDdrEvaluate(uint32_t kbps) {
  ++votes;
  if (ddrReady) ddr = gVideoDdrHeld = kbps;
  return ddrReady;
}
''' + source[source.index('VideoBurst gBurst;'):source.index('// Session transitions hold NativeOp.')] + r'''
void videoClockThermalActive(bool active) { if (!active) videoBurstReset(); }
''' + source[source.index('static void videoClockEvaluate('):source.index('// The last line of machdep.piano_video_vt_state')] + r'''

constexpr unsigned k720p = 3600, k1080p = 8160, k1440p = 14400, k4k = 32400;
constexpr uint64_t kHold = VideoBurst::kHoldUs;
void at(uint64_t when) {   // the delayed call runs when it is due
  while (alarmUs && alarmUs <= when) {
    tick = alarmUs;
    alarmUs = 0;
    videoBurstFire(nullptr, nullptr);
  }
  tick = when;
}
void idle() { assert(!alarmUs && !thermal.raised && ddr == gVideoMemKbps); }
void active() { assert(alarmUs && thermal.raised && ddr == 3216000); }
void pause() { at(tick + 1000000); idle(); }
void feed(unsigned slot, unsigned gap, unsigned mbpf, unsigned pictures = 4) {
  for (unsigned i = 0; i < pictures; ++i) {
    at(tick + gap);
    videoBurstSubmit(slot, mbpf);
  }
}
struct Seen { unsigned edges = 0; uint64_t raisedUs = 0, spanUs = 0; };
// A player at one rate for four seconds: pictures in decode batches, a deterministic jitter, one in `drop` missing.
Seen play(unsigned mbpf, unsigned fps, unsigned batch = 1, unsigned jitterUs = 0, unsigned streams = 1, unsigned drop = 0) {
  Seen seen;
  const uint64_t start = tick + 1000000;
  uint32_t random = 1;
  const unsigned calls = thermal.calls;
  for (unsigned i = 0; i < 4 * fps; ++i) {
    random = random * 1664525u + 1013904223u;
    if (drop && i % drop == drop - 1) continue;
    const uint64_t due = start + uint64_t(i / batch * batch) * 1000000 / fps + i % batch * 1500 +
                         (jitterUs ? (random >> 8) % jitterUs : 0);
    const uint64_t from = tick;
    const bool was = thermal.raised;
    const uint64_t off = alarmUs;
    at(due > tick ? due : tick);
    if (was) seen.raisedUs += (thermal.raised || !off ? tick : off) - from;
    for (unsigned slot = 0; slot < streams; ++slot) videoBurstSubmit(slot, mbpf);
  }
  seen.spanUs = tick - start;
  seen.edges = thermal.calls - calls;
  pause();
  return seen;
}
void raisedThroughout(const Seen &s) { assert(s.edges == 1 && s.raisedUs + 150000 >= s.spanUs); }
void neverRaised(const Seen &s) { assert(!s.edges); }
int main() {
  tick = 1;
  feed(0, 8333, k4k); idle(); // no timer, no unbounded vote
  gBurstCall = 1;
  // Players. One rise for the whole run: no toggling between pictures, batches or dropped pictures.
  raisedThroughout(play(k1080p, 60));
  raisedThroughout(play(k1080p, 60, 1, 8000));
  raisedThroughout(play(k1080p, 60, 1, 0, 1, 30));
  raisedThroughout(play(k1080p, 60, 4));
  raisedThroughout(play(k1440p, 60, 1, 8000));
  raisedThroughout(play(k4k, 24, 1, 10000));
  raisedThroughout(play(k4k, 30, 1, 15000));
  raisedThroughout(play(k4k, 30, 2));
  raisedThroughout(play(k4k, 60, 1, 8000));
  raisedThroughout(play(k4k, 120));
  raisedThroughout(play(k1080p, 30, 1, 0, 2));
  neverRaised(play(k720p, 30, 1, 15000));
  neverRaised(play(k720p, 60, 1, 8000));
  neverRaised(play(k1080p, 24, 1, 15000));
  neverRaised(play(k1080p, 30, 1, 15000));
  neverRaised(play(k1080p, 30, 2));
  // The first batch of three comes from idle and is a burst. The steady batches after it are 1080p30.
  for (unsigned batch : {3u, 4u}) {
    const Seen s = play(k1080p, 30, batch);
    assert(s.edges == 2 && s.raisedUs <= kHold);
  }
  // Scrubbing: three pictures at once, or 1440p within 60 ms. The hold is bounded and nothing re-arms it.
  feed(0, 2000, k1080p, 3); active();
  assert(alarmUs == tick + kHold);
  at(tick + kHold - 1); active();
  at(tick + 1); idle();
  pause();
  feed(0, 30000, k1440p, 2); idle();
  feed(0, 30000, k1440p, 1); active();
  pause();
  feed(0, 2000, k4k, 2); idle();   // two pictures are no pace
  pause();
  // Two sessions share one vote. The end of one leaves the other its own work only.
  feed(0, 8333, k4k, 24); active();
  const unsigned calls = thermal.calls, ddrVotes = votes;
  for (unsigned i = 0; i < 12; ++i) { feed(1, 8333, k1080p, 1); feed(0, 8333, k4k, 1); }
  assert(thermal.calls == calls && votes == ddrVotes);
  videoBurstEnd(1); active();
  videoBurstEnd(0); idle();        // drain and close release at once
  pause();
  for (unsigned i = 0; i < 12; ++i) { feed(0, 8333, k4k, 1); feed(1, 8333, k1080p, 1); }
  active();
  videoBurstEnd(0);
  assert(thermal.raised == (12 * k1080p * 1000000ull >= VideoBurst::kKeepRate * VideoBurst::kWindowUs));
  videoBurstEnd(1); idle();
  feed(0, 1000, 920, 400);         // more pictures than the window keeps
  active(); pause();
  for (auto die : {ThermalDie::passive, ThermalDie::critical, ThermalDie::incomplete, ThermalDie::none}) {
    feed(3, 5000, k1080p); active();
    gBringup.pst.thermalDie = die;
    videoBurstUpdate(); idle();
    feed(3, 5000, k1080p); idle();
    gBringup.pst.thermalDie = ThermalDie::normal;
  }
  gBringup.pst.thermalSkinValid = false;
  feed(0, 8333, k4k); idle();
  gBringup.pst.thermalSkinValid = true;
  gBringup.pst.thermalSkinLimited = true;
  feed(0, 8333, k4k); idle();
  gBringup.pst.thermalSkinLimited = false;
  ddrReady = false;
  const unsigned before = votes;
  feed(1, 8333, k4k, 8);
  assert(thermal.raised && votes == before + 1 && retries == 1);
  ddrReady = true;
  assert(videoBurstUpdate(true)); active();
  gBringup.coreFault = true;
  videoBurstUpdate(); idle();
  gBringup.coreFault = false;
  gVideoMemKbps = 4000000;
  feed(0, 8333, k4k); assert(thermal.raised && ddr == gVideoMemKbps);
  gSystemSleeping = true;
  videoBurstReset(); idle();
  gSystemSleeping = false;
  videoBurstFire(nullptr, nullptr); idle();
  videoBurstSubmit(0, k4k); idle();
  // The memory is raised before the core's clock and lowered after it (clockMoves).
  gVideoMemKbps = ddr = gVideoDdrHeld = 0;
  load.sessions = 1;
  for (const auto &[hz, kbps] : {std::pair{100000000ull, 567000u}, {500000000ull, 1608000u}, {100000000ull, 567000u}}) {
    load.hz = hz;
    load.kbps = kbps;
    videoClockEvaluate();
    assert(ddr == kbps && gBringup.power.opp == oppForLoad(hz));
  }
  puts("Video burst PASS: 1080p60/1440p60/4K24-120 held, 720p and 1080p24-30 baseline, scrubbing, overlap, thermal gates, hold, sleep, DDR baseline");
}
''')
checks = ['-O2'] if os.environ.get('PIANO_VIDEO_HOST_RELEASE') == '1' else [
    '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
binary = out / 'burst_host'
subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                *checks, '-I', video, '-I', video.parent / 'include', unit, '-o', binary], check=True)
subprocess.run([binary], check=True)
