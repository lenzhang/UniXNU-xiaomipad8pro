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
#include "VideoBurst.h"
using namespace pianovideo;
struct NativeOp { NativeOp() {} };
using thread_call_t = int;
using thread_call_param_t = void *;
constexpr int kMicrosecondScale = 1000, kIOReturnSuccess = 0;
uint64_t tick, alarmUs;
uint64_t nowUs() { return tick; }
void clock_interval_to_deadline(unsigned us, int scale, uint64_t *at) {
  assert(us && us <= VideoBurst::kExpiryUs && scale == kMicrosecondScale);
  *at = tick + us;
}
void thread_call_cancel(int call) { assert(call); alarmUs = 0; }
void thread_call_enter_delayed(int call, uint64_t at) { assert(call); alarmUs = at; }
bool gSystemSleeping;
struct Core {
  struct { ThermalDie thermalDie = ThermalDie::normal; bool thermalSkinLimited = false, thermalSkinValid = true; } pst;
  bool coreFault = false, quarantineReason = false, firstHfi = true, powered = true;
  bool domainPowerReady() { return powered; }
} gBringup;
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
uint32_t ddr = gVideoMemKbps;
bool ddrReady = true;
unsigned votes, retries;
void videoClockThermalKick(bool delayed) { assert(delayed); ++retries; }
bool videoDdrEvaluate(uint32_t kbps) {
  ++votes;
  if (ddrReady) ddr = kbps;
  return ddrReady;
}
''' + source[source.index('VideoBurst gBurst;'):source.index('// Session transitions hold NativeOp.')] + r'''
void feed(unsigned slot, unsigned gap, unsigned mbpf) {
  for (int i = 0; i < 4; ++i) {
    tick += gap;
    videoBurstSubmit(slot, mbpf);
  }
}
void idle() { assert(!alarmUs && !thermal.raised && ddr == gVideoMemKbps); }
int main() {
  feed(0, 8333, 32400); idle(); // no timer, no unbounded vote
  gBurstCall = 1;
  for (int i = 0; i < 16; ++i) {
    tick += 8333;
    videoBurstSubmit(0, 8160);
    videoBurstSubmit(1, 8160);
  }
  feed(2, 33333, 32400); idle();
  videoBurstReset();
  feed(0, 16667, 32400);
  assert(thermal.raised && ddr == 3216000 && alarmUs == tick + 40000);
  feed(1, 2000, 8160);
  assert(thermal.calls == 1 && votes == 1);
  videoBurstEnd(0);
  assert(thermal.raised);
  for (int i = 0; i < 4; ++i) videoBurstComplete(1);
  idle();
  feed(2, 8333, 32400);
  assert(thermal.raised);
  tick += 8000;
  videoBurstSubmit(2, 32400);
  tick = alarmUs; alarmUs = 0;
  videoBurstFire(nullptr, nullptr);
  assert(thermal.raised && alarmUs == tick + 8000);
  tick = alarmUs; alarmUs = 0;
  videoBurstFire(nullptr, nullptr); idle();
  for (auto die : {ThermalDie::passive, ThermalDie::critical, ThermalDie::incomplete, ThermalDie::none}) {
    feed(3, 5000, 8160); assert(thermal.raised);
    gBringup.pst.thermalDie = die;
    videoBurstUpdate(); idle();
    gBringup.pst.thermalDie = ThermalDie::normal;
  }
  gBringup.pst.thermalSkinValid = false;
  feed(0, 8333, 32400); idle();
  gBringup.pst.thermalSkinValid = true;
  gBringup.pst.thermalSkinLimited = true;
  feed(0, 8333, 32400); idle();
  gBringup.pst.thermalSkinLimited = false;
  ddrReady = false;
  const unsigned before = votes;
  feed(1, 8333, 32400);
  feed(1, 8333, 32400);
  assert(thermal.raised && votes == before + 1 && retries == 1);
  ddrReady = true;
  assert(videoBurstUpdate(true) && ddr == 3216000);
  gBringup.coreFault = true;
  videoBurstUpdate(); idle();
  gBringup.coreFault = false;
  gVideoMemKbps = 4000000;
  feed(0, 8333, 32400); assert(thermal.raised && ddr == gVideoMemKbps);
  gSystemSleeping = true;
  videoBurstReset(); idle();
  gSystemSleeping = false;
  videoBurstFire(nullptr, nullptr); idle();
  videoBurstSubmit(0, 32400); idle();
  puts("Video burst PASS: pace, overlap, thermal gates, idle, expiry, sleep, DDR baseline");
}
''')
checks = ['-O2'] if os.environ.get('PIANO_VIDEO_HOST_RELEASE') == '1' else [
    '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
binary = out / 'burst_host'
subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                *checks, '-I', video, '-I', video.parent / 'include', unit, '-o', binary], check=True)
subprocess.run([binary], check=True)
