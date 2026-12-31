// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the SHM bridge calls (../../include/PianoScmBridge.h) over the real Sm8750Scm.c and a scripted secure world.
// Run by run-devauth-host.py.
#include "PianoScmBridge.h"
#include <cassert>
#include <cstdio>
#include <cstring>

struct World {
  bool present = true;       // IS_CALL_AVAIL's answer for the enable call
  uint64_t enable = 0, create = 0, remove = 0;
  int64_t enableX0 = 0, removeX0 = 0;   // x0 of the enable and the delete call; 1 for ever: INTERRUPTED until the limit
  uint64_t handle = 0x77;
  unsigned enables = 0, creates = 0, deletes = 0, asked = 0;
  uint64_t last[8] = {};
};
static World w;
volatile uint32_t sm8750_scm_bridged = 0;

static int smc(void *, uint64_t regs[8])
{
  memcpy(w.last, regs, sizeof regs[0] * 8);
  const uint32_t fid = static_cast<uint32_t>(regs[0]);
  for (int i = 1; i < 8; ++i) regs[i] = 0xdead0000u + static_cast<unsigned>(i);
  regs[0] = 0;
  if (fid == 0x42000601) { ++w.asked; assert((w.last[2] & 0xffff) == 0x0c1c); regs[1] = w.present; }
  else if (fid == 0x42000c1c) { ++w.enables; regs[0] = uint64_t(w.enableX0); regs[1] = w.enable; }
  else if (fid == 0x42000c1e) { ++w.creates; assert(w.last[1] == 4); regs[1] = w.create; regs[2] = w.handle; }
  else if (fid == 0x42000c1d) { ++w.deletes; assert(w.last[1] == 1 && w.last[2] == w.handle); regs[0] = uint64_t(w.removeX0); regs[1] = w.remove; }
  else if (fid == 1) regs[0] = 1;   // the resume of an INTERRUPTED call
  else assert(!"a call nobody asked for");
  return 0;
}
static uint64_t now(void *) { static uint64_t t; return t += 10; }
static unsigned made;
static Sm8750ScmStatus answer;
static Sm8750ScmStatus named(void *context) { assert(context == &made); ++made; return answer; }
static void nap(void *, uint32_t) {}
static void lock(void *) {}

int main()
{
  static const Sm8750ScmOps ops = {nullptr, smc, now, nap, lock, lock, nullptr, nullptr, nullptr, nullptr};
  static Sm8750Scm scm;
  Sm8750ScmInit(&scm, &ops);
  Sm8750SmcResult r;
  uint64_t handle = 1;

  // While bridges are off the callers make no extra call at all.
  assert(piano_scm_bridge_begin(&scm, &sm8750_scm_bridged, 0x880000000, 4096, &handle) == 0 && handle == 0);
  piano_scm_bridge_end(&scm, handle);
  assert(!w.creates && !w.deletes && !w.asked);

  // No such call, not supported, refused: the word stays 0.
  w.present = false;
  assert(piano_scm_bridge_enable(&scm, &sm8750_scm_bridged, &r) == 0 && !w.enables && !sm8750_scm_bridged);
  w.present = true;
  w.enable = 4;
  assert(piano_scm_bridge_enable(&scm, &sm8750_scm_bridged, &r) == 0 && !sm8750_scm_bridged);
  w.enable = 1;
  assert(piano_scm_bridge_enable(&scm, &sm8750_scm_bridged, &r) == -1 && r.x1 == 1 && !sm8750_scm_bridged);
  w.enableX0 = -2;
  assert(piano_scm_bridge_enable(&scm, &sm8750_scm_bridged, &r) == -1 && r.x0 == -2 && !sm8750_scm_bridged);

  // No answer: nobody may believe in the old mode. The next enable makes no second call, and a buffer needs a bridge that is made.
  w.enableX0 = 1;
  Sm8750ScmSetLimit(&scm, 1000, nullptr);
  assert(piano_scm_bridge_enable(&scm, &sm8750_scm_bridged, &r) == -1 && r.status == Sm8750ScmTimeout);
  assert(sm8750_scm_bridged == PianoScmBridgeUnknown);
  Sm8750ScmSetLimit(&scm, 0, nullptr);
  w.enableX0 = 0;
  const unsigned unanswered = w.enables;
  assert(piano_scm_bridge_enable(&scm, &sm8750_scm_bridged, &r) == -1 && w.enables == unanswered);
  w.create = 2;
  assert(piano_scm_bridge_begin(&scm, &sm8750_scm_bridged, 0x880004000, 4096, &handle) == -1);
  w.create = 0;
  assert(piano_scm_bridge_begin(&scm, &sm8750_scm_bridged, 0x880004000, 4096, &handle) == 0 && handle == 0x77 && w.creates == 2);
  w.creates = 0;
  sm8750_scm_bridged = PianoScmBridgeOff;
  w.enable = 0;
  assert(piano_scm_bridge_enable(&scm, &sm8750_scm_bridged, &r) == 1 && sm8750_scm_bridged);
  const unsigned enables = w.enables;
  assert(piano_scm_bridge_enable(&scm, &sm8750_scm_bridged, &r) == 1 && w.enables == enables);   // once

  // The words of Linux's qcom_tzmem_init_area for one read-write owner, HLOS.
  assert(piano_scm_bridge_begin(&scm, &sm8750_scm_bridged, 0x880004000, 0x10000, &handle) == 0 && handle == 0x77);
  assert(w.last[2] == 0x880004006 && w.last[3] == 0x880004006 && w.last[4] == 0x10200 && w.last[5] == 3);
  assert(piano_scm_bridge_end(&scm, handle) == 0);
  assert(w.creates == 1 && w.deletes == 1);

  // Not whole pages, or refused: no call may follow, and there is no handle to delete.
  assert(piano_scm_bridge_begin(&scm, &sm8750_scm_bridged, 0x880004100, 4096, &handle) == -1 && !handle);
  assert(piano_scm_bridge_begin(&scm, &sm8750_scm_bridged, 0x880004000, 100, &handle) == -1 && !handle);
  assert(piano_scm_bridge_begin(&scm, &sm8750_scm_bridged, 0x880004000, 0, &handle) == -1 && !handle && w.creates == 1);
  w.create = 2;
  assert(piano_scm_bridge_begin(&scm, &sm8750_scm_bridged, 0x880004000, 4096, &handle) == -1 && !handle);
  piano_scm_bridge_end(&scm, handle);
  assert(w.creates == 2 && w.deletes == 1);

  // One call with its page: the page goes back only when the call and the bridge both have a certain end.
  int called = 0;
  Sm8750ScmStatus status;
  const auto around = [&] { made = 0; return piano_scm_bridge_around(&scm, &sm8750_scm_bridged, 0x880004000, 4096, named, &made, &called, &status); };
  const unsigned deletes = w.deletes;
  assert(!around() && !called && !made && w.deletes == deletes);                                  // no bridge: no call, page kept
  w.create = 0;
  assert(around() && called && made == 1 && status == Sm8750ScmOk && w.deletes == deletes + 1);
  answer = Sm8750ScmError;                                                                        // refused: an answer all the same
  assert(around() && called && status == Sm8750ScmError && w.deletes == deletes + 2);
  answer = Sm8750ScmTimeout;                                                                      // still the secure world's
  assert(!around() && called && w.deletes == deletes + 2);
  answer = Sm8750ScmOk;
  w.removeX0 = -2;                                                                                // the delete fails, is busy, says no
  assert(!around() && called && status == Sm8750ScmOk);
  w.removeX0 = -12;
  assert(!around());
  w.removeX0 = 0;
  w.remove = 5;
  assert(!around());
  w.remove = 0;
  w.removeX0 = 1;                                                                                 // or never answers
  Sm8750ScmSetLimit(&scm, 1000, nullptr);
  assert(!around());
  Sm8750ScmSetLimit(&scm, 0, nullptr);
  w.removeX0 = 0;
  w.handle = 0;                                                                                   // a bridge that cannot be named
  assert(!around() && called);
  sm8750_scm_bridged = PianoScmBridgeOff;
  const unsigned creates = w.creates;
  assert(around() && called && w.creates == creates);
  puts("PASS: SHM bridges: off means no call, on is said once, the words, refusals, no answer, and which pages may go back");
}
