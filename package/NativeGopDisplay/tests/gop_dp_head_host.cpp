// SPDX-License-Identifier: GPL-2.0-or-later
#include "GopDpHead.h"
#include <cstdio>
#include <cstdlib>

static unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::abort(); } } while (0)

int main()
{
  using namespace pianodpd;
  using gopdp::physicalEnabled;
  CHECK(!physicalEnabled(0, false) && !physicalEnabled(2, false) && !physicalEnabled(1, true));
  CHECK(physicalEnabled(1, false));
  CHECK(gopdp::dotPitch(1920, 0) == 96 && gopdp::dotPitch(1920, 527) == 93);
  Request request;
  CHECK(valid(request));
  request.version++;
  CHECK(!valid(request));
  request.version = kVersion;
  request.size--;
  CHECK(!valid(request));

  gopdp::HeadState state;
  Head head;
  CHECK(!gopdp::publishable(head) && !state.observe(head).unplug && !state.lit());
  head = {2, {0x4c2d, 1, 527, 296, 12345},
          {{2200, 1920, 44, 148, 88, true}, {1125, 1080, 5, 36, 4, true}, 148500000, 60u << 16},
          1000, UINT32_MAX};
  // A display that never showed anything is not plugged.
  auto dark = head;
  dark.dark = true;
  CHECK(!state.observe(dark).plug && !state.lit());
  CHECK(gopdp::publishable(head) && state.observe(head).plug && state.lit());
  CHECK(!state.observe(head).plug && !state.observe(head).vblank);
  head.frame = 0;
  CHECK(state.observe(head).vblank);
  auto stale = head;
  stale.frame = UINT32_MAX;
  CHECK(!state.observe(stale).vblank);
  stale.frame = 0;
  CHECK(!state.observe(stale).vblank);
  stale.generation = 1;
  CHECK(!state.observe(stale).plug && state.lit());
  auto changed = head;
  changed.timingId++;
  changed.frame++;
  CHECK(!state.observe(changed).vblank);

  // Its sleep, or a link that trains again: no unplug, no vsync, and the same display back with a new session.
  dark = head;
  dark.dark = true;
  auto change = state.observe(dark);
  CHECK(!change.unplug && !change.plug && !change.vblank && !state.lit());
  dark.frame += 5;
  CHECK(!state.observe(dark).vblank);
  auto again = head;
  again.generation = 3;
  again.frame = 1;
  CHECK(state.same(again));
  change = state.observe(again);
  CHECK(change.resumed && !change.unplug && !change.plug && !change.vblank && state.lit());
  CHECK(!state.observe(again).resumed);
  // The dark head of the session before comes late.
  CHECK(!state.observe(dark).unplug && state.lit());

  // Dark, then away.
  dark = again;
  dark.dark = true;
  state.observe(dark);
  CHECK(state.observe({}).unplug && !state.lit() && !state.observe({}).unplug);
  // The same monitor plugged again is a new display.
  CHECK(!state.observe(again).plug);
  again.generation = 4;
  change = state.observe(again);
  CHECK(change.plug && !change.unplug && !change.resumed);
  // Another mode, and another monitor, at the next session.
  again.generation = 5;
  again.timingId++;
  CHECK(!state.same(again));
  change = state.observe(again);
  CHECK(change.plug && change.unplug);
  again.generation = 6;
  again.sink.serial++;
  change = state.observe(again);
  CHECK(change.plug && change.unplug && state.lit());

  // The modes a display refused: out of its list while it stays, except the one it runs in.
  gopdp::RefusedModes refused;
  Head runs = head;
  HeadMode list[3] = {{head.mode, head.timingId}, {head.mode, 7}, {head.mode, 8}};
  CHECK(refused.strip(list, 3, runs) == 3);
  refused.add(runs.sink, 7);
  refused.add(runs.sink, 7);
  CHECK(refused.strip(list, 3, runs) == 2 && list[0].id == head.timingId && list[1].id == 8);
  refused.add(runs.sink, head.timingId);
  CHECK(refused.strip(list, 2, runs) == 2);
  auto other = runs;
  other.sink.serial += 9;
  HeadMode again7[1] = {{head.mode, 7}};
  CHECK(refused.strip(again7, 1, other) == 1 && refused.strip(again7, 1, runs) == 1);
  refused.add(runs.sink, 7);
  refused.clear();
  CHECK(refused.strip(again7, 1, runs) == 1);
  for (uint32_t id = 100; id < 200; ++id) refused.add(runs.sink, id);

  // Jobs: a paused or shown frame owes nothing, a refused one is brought again, black has nothing to bring.
  CHECK(gopdp::settled(true, true, false) && gopdp::settled(true, false, true) && !gopdp::settled(true, false, false));
  CHECK(gopdp::settled(false, false, false));
  std::printf("NativeGopDisplay DP head: %u checks, 0 failures\n", checks);
}
