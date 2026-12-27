// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the storage clock floor (StorageVote.h). With -DSTORAGE_VOTE_GLUE also of the scheduler callbacks' side
// (StorageVote.inc over SchedulerCallbacks.inc), on the fixture of tests/schedutil_host.cpp:
//   c++ -std=c++20 -Wall -Wextra -Werror -I package/PianoThermal [-DSTORAGE_VOTE_GLUE -I package/PianoThermal/tests] StorageVoteTest.cpp
#ifdef STORAGE_VOTE_GLUE
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"        // its main, not called here, is no main any more
#pragma clang diagnostic ignored "-Wunused-function"
#define main schedutilHostMain
#include "schedutil_host.cpp"
#undef main
#pragma clang diagnostic pop
namespace {
#include "StorageVote.inc"
}
#else
#include <cstdio>
#include <cstdlib>
#include "StorageVote.h"
using namespace pianothermal;
static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::abort(); } } while (0)
#endif

static void testFloorWord()
{
  storage::Floor<2> f;
  CHECK(!f.level(0) && !f.level(1));
  CHECK(!f.request(false) && f.request(true) && !f.request(true));   // one change, however often it is said
  CHECK(!f.level(0));                                                // nothing before the thermal pass allowed it
  f.allow(0, 4);
  f.allow(1, 3);
  CHECK(!f.level(0));
  f.permit(true);
  CHECK(f.level(0) == 4 && f.level(1) == 3);
  f.allow(1, 0);                                                     // one cluster too warm
  CHECK(f.level(0) == 4 && !f.level(1));
  f.permit(false);
  CHECK(!f.level(0));
  f.permit(true);
  CHECK(f.request(false) && !f.level(0));                            // at rest: nothing, whatever is allowed
}

#ifdef STORAGE_VOTE_GLUE
static unsigned levelOf(unsigned d) { return scheduler.domains[d].current; }
static void testClusters()
{
  setup();
  uint64_t us = 1000000;
  ThreadLoad light{us, 0, 0, 0};
  perfcontrol_thread_data waiter{7, &light};
  const auto settle = [&] { for (unsigned d = 0; d < 2; ++d) channels[d].lastWriteUs = 0; };
  const auto rest = [&] {                                            // the waiter ran for a moment, then both clusters idle
    switchAt(0, us += 200000, idle, waiter);
    settle();
    switchAt(0, us += 100, waiter, idle);
    settle();
    switchAt(6, us += 200, idle, idle);
    settle();
  };
  rest();
  CHECK(!levelOf(0) && !levelOf(1));
  gStorageFloor.permit(true);
  gStorageFloor.allow(0, 1);
  gStorageFloor.allow(1, 2);

  // Up at once, without a switch, and it holds through the switches of a thread that hardly runs.
  nowUs = us += 200;
  storageBoost(true);
  CHECK(levelOf(0) == 1 && levelOf(1) == 2 && gPd[0].set == 1 && gPd[1].set == 2 && !anyLockHeld());
  CHECK(memoryLevel[0] == 1 && memoryLevel[1] == 2);                 // storage's clock brings the memory's rate with it
  for (unsigned i = 0; i < 20; ++i) {
    switchAt(0, us += 5000, idle, waiter);
    switchAt(0, us += 100, waiter, idle);
    CHECK(levelOf(0) == 1 && levelOf(1) == 2);
  }
  // A ceiling under the floor wins, and so does a cluster's own refusal.
  scheduler.domains[1].policy.ceiling = 1;
  switchAt(6, us += 5000, idle, waiter);
  CHECK(levelOf(1) == 1);
  gStorageFloor.allow(1, 0);
  switchAt(6, us += 5000, waiter, idle);
  CHECK(!levelOf(1) && levelOf(0) == 1);
  scheduler.domains[1].policy.ceiling = 3;
  gStorageFloor.allow(1, 2);

  // The end writes nothing: the next switch of each cluster gives its clock back. Twice changes nothing.
  switchAt(6, us += 5000, idle, idle);
  CHECK(levelOf(0) == 1 && levelOf(1) == 2);
  const uint64_t writes = gFcChanges;
  nowUs = us += 5000;
  storageBoost(false);
  nowUs = us += 5000;
  storageBoost(false);
  CHECK(levelOf(0) == 1 && levelOf(1) == 2 && gFcChanges == writes);
  CHECK(memoryLevel[0] == 1 && memoryLevel[1] == 2);                 // the end is deferred: the memory still hears the held clocks
  switchAt(0, us += 200, idle, idle);
  switchAt(6, us += 200, idle, idle);
  CHECK(!levelOf(0) && !levelOf(1) && gFcChanges == writes + 2);
  CHECK(!memoryLevel[0] && !memoryLevel[1]);                         // the next switches give them back, and the memory hears it

  // A busy core keeps what it asks for itself: the end of storage's floor takes nothing from it.
  ThreadLoad heavy{us, schedutil::kUtilOne, schedutil::kUtilOne, schedutil::kUtilOne};
  perfcontrol_thread_data worker{7, &heavy};
  switchAt(0, us += 5000, idle, worker);
  const unsigned own = levelOf(0);
  CHECK(own > 1);
  nowUs = us += 5000;
  storageBoost(true);
  CHECK(levelOf(0) >= own);
  nowUs = us += 5000;
  storageBoost(false);
  CHECK(levelOf(0) >= own);
  switchAt(0, us += 5000, worker, idle);
  switchAt(0, us += 200000, idle, waiter);
  switchAt(0, us += 100, waiter, idle);

  // The reader itself runs on when the last command ends: from the next switch its core has its own small demand, not the level held for storage.
  gStorageFloor.allow(0, 2);
  nowUs = us += 5000;
  storageBoost(true);
  switchAt(0, us += 5000, idle, waiter);
  CHECK(levelOf(0) == 2);
  nowUs = us += 200;
  storageBoost(false);
  switchAt(0, us += 200, waiter, waiter);
  CHECK(levelOf(0) < 2 && scheduler.cores[0].running);
  switchAt(0, us += 5000, waiter, idle);
  gStorageFloor.allow(0, 1);

  // The thermal pass has the callbacks paused: the word alone, and the next pass finds it.
  for (auto &ds : scheduler.domains) ds.policy.enabled = false;
  const unsigned before = levelOf(0);
  nowUs = us += 5000;
  storageBoost(true);
  CHECK(levelOf(0) == before && gStorageFloor.level(0) == 1);
  for (auto &ds : scheduler.domains) ds.policy.enabled = true;
  CHECK(schedTarget(scheduler, scheduler.domains[0], scheduler.domains[0].policy, us) == 1);
  storageBoost(false);
  CHECK(!gStorageFloor.level(0));

  // Without the event governor the word changes and no domain is touched.
  unregisterPerfcontrol(scheduler);
  storageBoost(true);
  CHECK(gStorageFloor.level(0) == 1);
  storageBoost(false);
  CHECK(!gStorageFloor.level(0) && !gStorageFloor.level(1));
}
#endif

int main()
{
  testFloorWord();
#ifdef STORAGE_VOTE_GLUE
  testClusters();
#endif
  std::printf("StorageVoteTest: %u checks passed\n", checks);
}
