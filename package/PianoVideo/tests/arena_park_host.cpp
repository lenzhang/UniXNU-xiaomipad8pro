// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// arenaFree's park decision (VideoArena.h arenaPark; REA-arena-reuse: on pad2 step-3 0 of 505 session arenas were reused). The
// gate no longer reads machdep.piano_vm_pressure_level (kernel_sysctlbyname refuses it with EPERM: no CTLFLAG_KERN); it relies on
// the level the pressure handler latched into cache.pressured. A backing parks exactly when the lock and the decay timer exist,
// `pressured` is false and `idle` is empty; every other refusal of a decaying backing emits exactly one note naming the values the
// gate saw; a park and the teardown path (decay false, or no backing) emit none.
// c++ -std=c++20 -O1 -Wall -Wextra -Werror -I .. -I ../../include arena_park_host.cpp -o /tmp/arena_park_host && /tmp/arena_park_host
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include "VideoArena.h"

using namespace pianovideo;
using namespace pianovideo::session;

unsigned checks;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } ++checks; } while (0)

namespace {
struct Backing { unsigned bytes = 717225984; };

// One combination of the kext's state.
struct Case {
  bool decay, lock, timer, idleHeld, pressured;
};

struct Env {
  const Case &c;
  explicit Env(const Case &cc) : c(cc) {}
  unsigned locks = 0, unlocks = 0, parkedCalls = 0;
  uint64_t parkedDeadline = 0;
  std::vector<std::string> lines;
  bool hasLock() { return c.lock; }
  void lock() { ++locks; }
  void unlock() { ++unlocks; }
  uint64_t deadline() { return 1234; }
  bool hasTimer() { return c.timer; }
  void parked(Backing *, uint64_t d) { ++parkedCalls; parkedDeadline = d; }
  void emit(const char *line) { lines.emplace_back(line); }
};

// The documented decision, on a copy of the cache.
bool oracle(const Case &c, Backing *backing, ArenaCache<Backing> cache)
{
  if (!(backing && c.decay && c.lock && c.timer)) return false;
  return cache.park(backing, 1234);   // refuses on idle held or pressured
}

std::string expectedNote(const Case &c)
{
  // Flags of steps the gate never reached (no lock) print 0.
  char text[200];
  std::snprintf(text, sizeof text, "session arena park refused: decay 1 lock %u decay-call %u idle-held %u pressured %u",
                c.lock ? 1u : 0u, c.lock && c.timer ? 1u : 0u, c.lock && c.idleHeld ? 1u : 0u, c.lock && c.pressured ? 1u : 0u);
  return text;
}

unsigned combos, parkedCount, refusedCount, silent;

void one(const Case &c, bool haveBacking)
{
  Backing mine, other;
  ArenaCache<Backing> cache;
  if (c.idleHeld) CHECK(cache.park(&other, 99));
  cache.pressured = c.pressured;   // a latch the pressure() callback set; park refuses on it
  const bool want = oracle(c, haveBacking ? &mine : nullptr, cache);
  Env env(c);
  Backing *before = cache.idle;
  const bool got = arenaPark(env, cache, haveBacking ? &mine : nullptr, c.decay);
  ++combos;
  CHECK(got == want);   // the park decision is unchanged
  if (got) {
    ++parkedCount;
    CHECK(env.lines.empty() && cache.idle == &mine && cache.deadline == 1234);
    CHECK(env.parkedCalls == 1 && env.parkedDeadline == 1234 && env.locks == 1 && env.unlocks == 1);
    return;
  }
  CHECK(env.parkedCalls == 0 && cache.idle == before && env.locks == env.unlocks && env.locks <= 1);   // nothing parked, lock balanced
  if (!haveBacking || !c.decay) {
    ++silent;   // the teardown path: nothing read, nothing noted
    CHECK(env.lines.empty() && env.locks == 0);
    return;
  }
  ++refusedCount;
  CHECK(env.lines.size() == 1);   // exactly one note per refusal
  CHECK(env.lines[0] == expectedNote(c));
  CHECK(env.locks == (c.lock ? 1u : 0u));   // the cache lock is taken exactly when it exists
}

void everyCombination()
{
  for (int decay = 0; decay < 2; ++decay)
    for (int lock = 0; lock < 2; ++lock)
      for (int timer = 0; timer < 2; ++timer)
        for (int idleHeld = 0; idleHeld < 2; ++idleHeld)
          for (int pressured = 0; pressured < 2; ++pressured) {
            const Case c{decay != 0, lock != 0, timer != 0, idleHeld != 0, pressured != 0};
            one(c, true);
            if (!decay) one(c, false);   // no backing: also the teardown path
          }
}

// The named inputs, one at a time: the refusal that each is, spelled out.
void named()
{
  Backing b, c2;
  const Case base{true, true, true, false, false};
  { ArenaCache<Backing> cache; Env e(base); CHECK(arenaPark(e, cache, &b, true) && e.lines.empty()); CHECK(cache.idle == &b); }   // parks
  { ArenaCache<Backing> cache; CHECK(cache.park(&b, 1)); Env e(base); CHECK(!arenaPark(e, cache, &c2, true));
    CHECK(e.lines.size() == 1 && e.lines[0] == "session arena park refused: decay 1 lock 1 decay-call 1 idle-held 1 pressured 0");
    CHECK(cache.idle == &b); }
  { ArenaCache<Backing> cache; cache.pressure(0, 1);   // level != NORMAL latches pressured, as the registered handler does
    Env e(base); CHECK(!arenaPark(e, cache, &c2, true));
    CHECK(e.lines.size() == 1 && e.lines[0] == "session arena park refused: decay 1 lock 1 decay-call 1 idle-held 0 pressured 1");
    CHECK(cache.idle == nullptr); }
  { ArenaCache<Backing> cache; cache.pressure(0, 1); cache.pressure(0, 0);   // the level returned to NORMAL: parks again
    Env e(base); CHECK(arenaPark(e, cache, &b, true) && e.lines.empty()); }
  Case noTimer = base; noTimer.timer = false;
  { ArenaCache<Backing> cache; Env e(noTimer); CHECK(!arenaPark(e, cache, &b, true));
    CHECK(e.lines.size() == 1 && e.lines[0] == "session arena park refused: decay 1 lock 1 decay-call 0 idle-held 0 pressured 0"); }
  Case noLock = base; noLock.lock = false;
  { ArenaCache<Backing> cache; Env e(noLock); CHECK(!arenaPark(e, cache, &b, true));
    CHECK(e.lines.size() == 1 && e.lines[0] == "session arena park refused: decay 1 lock 0 decay-call 0 idle-held 0 pressured 0");
    CHECK(e.locks == 0); }
  { ArenaCache<Backing> cache; Env e(base); CHECK(!arenaPark(e, cache, &b, false) && e.lines.empty() && e.locks == 0); }   // teardown: silent
  { ArenaCache<Backing> cache; Env e(base); Backing *none = nullptr; CHECK(!arenaPark(e, cache, none, true) && e.lines.empty()); }
}

// The hand-back direction (unified-memory rule: the cache is on demand and gives its pages back). The cache holds at most one
// arena; a parked arena goes back to the caller (who frees it) on pressure, on a wired shortage at NORMAL, and at its deadline;
// once pressure latched, the next close does not park.
void handBack()
{
  Backing b, c2;
  const Case base{true, true, true, false, false};
  { ArenaCache<Backing> cache; Env e(base); CHECK(arenaPark(e, cache, &b, true));
    CHECK(cache.pressure(0, 1) == &b && cache.idle == nullptr && cache.pressured);   // pressure after the park: handed back
    Env e2(base); CHECK(!arenaPark(e2, cache, &c2, true) && cache.idle == nullptr);   // and the next close is freed, not parked
    CHECK(e2.lines.size() == 1 && e2.lines[0] == "session arena park refused: decay 1 lock 1 decay-call 1 idle-held 0 pressured 1"); }
  { ArenaCache<Backing> cache; Env e(base); CHECK(arenaPark(e, cache, &b, true));
    CHECK(cache.pressure(PIANO_VM_PRESSURE_WIRED_SHORTAGE, 0) == &b && cache.idle == nullptr && !cache.pressured);   // shortage at NORMAL
    Env e2(base); CHECK(arenaPark(e2, cache, &c2, true) && cache.idle == &c2); }   // not latched: the next close parks again
  { ArenaCache<Backing> cache; Env e(base); CHECK(arenaPark(e, cache, &b, true) && cache.deadline == 1234);
    CHECK(cache.expire(1233) == nullptr && cache.idle == &b);   // before the deadline it stays
    CHECK(cache.expire(1234) == &b && cache.idle == nullptr); }   // at the deadline the decay call hands it back
  { ArenaCache<Backing> cache; Env e(base); CHECK(arenaPark(e, cache, &b, true));
    Env e2(base); CHECK(!arenaPark(e2, cache, &c2, true) && cache.idle == &b); }   // one arena at most: a second close is freed
}

// The kext calls the helper and adds nothing of its own around it: arenaFree has the one call, and the old inline gate is gone.
std::string slurp(const char *path)
{
  std::ifstream f(path);
  std::stringstream s;
  s << f.rdbuf();
  return s.str();
}
size_t occurrences(const std::string &text, const std::string &needle)
{
  size_t n = 0;
  for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) ++n;
  return n;
}
void kextWiring()
{
  std::string kext = slurp("../PianoVideo.cpp");
  if (kext.empty()) kext = slurp("package/PianoVideo/PianoVideo.cpp");
  CHECK(!kext.empty());
  CHECK(occurrences(kext, "session::arenaPark(env, arenaCache, backing, decay)") == 1);
  CHECK(occurrences(kext, "arenaCache.park(") == 0);   // the only park is the helper's
  // The in-kernel sysctl read always fails with EPERM (no CTLFLAG_KERN): the kext must not read the level that way.
  CHECK(occurrences(kext, "machdep.piano_vm_pressure_level") == 0 && occurrences(kext, "session arena park refused") == 0);
}
}  // namespace

int main()
{
  everyCombination();
  named();
  handBack();
  kextWiring();
  CHECK(combos >= 32 && parkedCount > 0 && refusedCount > 0 && silent > 0);
  std::printf("arena park PASS: the park gate over %u input combinations (%u parked, %u refused, %u teardown), "
              "each refusal of a decaying backing emits exactly one note naming its inputs, a park and the teardown path none (%u checks)\n",
              combos, parkedCount, refusedCount, silent, checks);
  return 0;
}
