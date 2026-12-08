// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I../../include -I../../PianoKeyboard -I"${camera_pressure_gen:=$(mktemp -d)}$(python3 ../../../tooling/camera/sensor-tables.py header ../../../data/camera "${camera_pressure_gen:?}/CameraTables.h")" camera_pressure_host.cpp -o /tmp/camera_pressure_host && /tmp/camera_pressure_host ; camera_rc=$?; rm -f "${camera_pressure_gen:?}/CameraTables.h"; rmdir "$camera_pressure_gen"; exit "$camera_rc"
// The camera's VM pressure call (k27 0136, the background class; PianoCamera.cpp pressureIdleDma): the gate and the
// early expiry over the production DmaLease (CameraStream.h). A live stream, a queued capture or the worker holding
// the serve lock does nothing; otherwise the idle window's expiry comes now and the worker's own timeout path (the
// single owner of the release) frees the backing. The worker's reap is modeled here by expire(), as serve does.
#include "../CameraStream.h"
#include <cstdio>
#include <cstdlib>
using namespace pianocamera;
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
int main()
{
  unsigned checks=0;
  constexpr uint64_t now=1000000, window=30000000;   // an "idle 30 s" deadline, in ticks
  Dma backing;
  backing.bytes=16u<<20; backing.cookie=(void*)backing.bytes; backing.cpu=(uint8_t*)backing.cookie;
  backing.pa=0x880000000ull; backing.tables=(uint64_t*)backing.cookie; backing.tableCookie=(void*)4096;
  DmaLease lease;
  lease.install(backing);
  CHECK(lease.ready() && !lease.busy() && !lease.deadline());
  ++checks;
  // The stream has the lease: nothing may be taken back whatever the pressure, live or not.
  Dma taken;
  CHECK(lease.take(backing.bytes,true,taken));
  CHECK(lease.busy());
  CHECK(!pressureIdleDmaWanted(false,false,false,lease));
  CHECK(!pressureIdleDmaWanted(true,true,true,lease));
  CHECK(lease.deadline()==0 && lease.busy());   // a taken lease is untouched: same state after the call
  checks+=4;
  // The safe teardown parks the idle lease with its 30 s window.
  CHECK(lease.giveBack(taken, now+window));
  CHECK(!lease.busy() && lease.deadline()==now+window && lease.ready());
  // The worker's own reap at the moment of the pressure call: the window has not passed, nothing is freed.
  CHECK(lease.expire(now).cookie==nullptr);
  // Not live, nothing queued, the worker is sleeping: the call pulls the deadline in.
  CHECK(pressureIdleDmaWanted(false,false,false,lease));
  CHECK(lease.deadline()==1);
  // The worker's wait times out at once and its reap (the single owner) frees the backing.
  Dma expired=lease.expire(now);
  CHECK(expired.cookie==backing.cookie && expired.bytes==backing.bytes);
  CHECK(!lease.ready() && !lease.deadline());
  checks+=5;
  // Live stream, queued capture or the worker holding the serve lock: no-op, the idle window stays as it was.
  // The worker allocated new backing for the next capture: install, take, park it again.
  lease.install(backing);
  CHECK(lease.take(backing.bytes,true,taken) && lease.giveBack(taken, now+window) && lease.deadline()==now+window);
  CHECK(!pressureIdleDmaWanted(true,false,false,lease) && lease.deadline()==now+window);
  CHECK(!pressureIdleDmaWanted(false,true,false,lease) && lease.deadline()==now+window);
  CHECK(!pressureIdleDmaWanted(false,false,true,lease) && lease.deadline()==now+window);
  checks+=4;
  // Nothing parked (the level-5 keepIdleDma is off, deadline 0): the call does nothing, the backing stays owned.
  Dma parked;
  CHECK(lease.take(backing.bytes,true,parked) && lease.giveBack(parked, 0) && lease.deadline()==0);
  CHECK(!pressureIdleDmaWanted(false,false,false,lease) && lease.ready() && lease.deadline()==0);
  CHECK(lease.expire(now).cookie==nullptr);   // an unparked backing is never freed by the pressure path
  checks+=3;
  // A live stream again, mid-window: take() clears the deadline, the pressure sees the taken lease and stops.
  CHECK(lease.take(backing.bytes,true,taken) && !pressureIdleDmaWanted(false,false,false,lease));
  CHECK(lease.giveBack(taken, now+window));
  CHECK(pressureIdleDmaWanted(false,false,false,lease) && lease.expire(now).cookie==backing.cookie);   // the expiry now
  checks+=3;
  std::printf("PASS: camera pressure call (k27 0136, background class): %u checks: a taken lease is never taken back "
      "whatever the pressure; a live stream, a queued capture or the worker holding the serve lock does nothing and "
      "leaves the 30 s window; otherwise the idle expiry comes now and the worker's own reap (single owner) frees the "
      "backing; an unparked backing stays owned\n", checks);
  return 0;
}
