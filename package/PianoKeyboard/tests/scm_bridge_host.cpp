// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the SHM bridge calls (../../include/PianoScmBridge.h) over the real Sm8750Scm.c and a scripted secure world.
// Run by run-devauth-host.py.
#include "PianoScmBridge.h"
#include <cassert>
#include <cstdio>
#include <cstring>

struct World {
  bool present = true;       // IS_CALL_AVAIL's answer for the enable call
  uint64_t enable = 0, create = 0;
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
  else if (fid == 0x42000c1c) { ++w.enables; assert(w.last[1] == 0); regs[1] = w.enable; }
  else if (fid == 0x42000c1e) { ++w.creates; assert(w.last[1] == 4); regs[1] = w.create; regs[2] = w.handle; }
  else if (fid == 0x42000c1d) { ++w.deletes; assert(w.last[1] == 1 && w.last[2] == w.handle); }
  else assert(!"a call nobody asked for");
  return 0;
}
static uint64_t now(void *) { static uint64_t t; return t += 10; }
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
  w.enable = 0;
  assert(piano_scm_bridge_enable(&scm, &sm8750_scm_bridged, &r) == 1 && sm8750_scm_bridged);
  const unsigned enables = w.enables;
  assert(piano_scm_bridge_enable(&scm, &sm8750_scm_bridged, &r) == 1 && w.enables == enables);   // once

  // The words of Linux's qcom_tzmem_init_area for one read-write owner, HLOS.
  assert(piano_scm_bridge_begin(&scm, &sm8750_scm_bridged, 0x880004000, 0x10000, &handle) == 0 && handle == 0x77);
  assert(w.last[2] == 0x880004006 && w.last[3] == 0x880004006 && w.last[4] == 0x10200 && w.last[5] == 3);
  piano_scm_bridge_end(&scm, handle);
  assert(w.creates == 1 && w.deletes == 1);

  // Not whole pages, or refused: no call may follow, and there is no handle to delete.
  assert(piano_scm_bridge_begin(&scm, &sm8750_scm_bridged, 0x880004100, 4096, &handle) == -1 && !handle);
  assert(piano_scm_bridge_begin(&scm, &sm8750_scm_bridged, 0x880004000, 100, &handle) == -1 && !handle);
  assert(piano_scm_bridge_begin(&scm, &sm8750_scm_bridged, 0x880004000, 0, &handle) == -1 && !handle && w.creates == 1);
  w.create = 2;
  assert(piano_scm_bridge_begin(&scm, &sm8750_scm_bridged, 0x880004000, 4096, &handle) == -1 && !handle);
  piano_scm_bridge_end(&scm, handle);
  assert(w.creates == 2 && w.deletes == 1);
  puts("PASS: SHM bridges: off means no call, on is said once, the create and delete words, refusals");
}
