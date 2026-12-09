// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// arenaFree's park decision (VideoArena.h arenaPark; REA-arena-reuse: on pad2 step-3 0 of 505 session arenas were reused and each
// close printed only "session arena freed"). The decision is unchanged for every input combination: decay false, no lock, the
// sysctl's rc != 0, a size mismatch, a level other than NORMAL, no decay thread call, a park refused because an idle backing is
// held, a park refused because the cache is pressured; a backing parks exactly when the pre-note code parked it (the oracle
// below is that code's condition, copied). Each refusal of a backing asked to decay emits exactly one note naming the inputs
// the gate saw; a successful park and the teardown path (decay false, or no backing) emit none.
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

// One combination of what the kernel would answer. rc/size/level are the sysctl's; the rest is the kext's state.
struct Case {
  bool decay, lock;
  int rc;
  bool sizeOk;
  int level;
  bool timer, idleHeld, pressured;
};

struct Env {
  const Case &c;
  explicit Env(const Case &cc) : c(cc) {}
  unsigned sysctls = 0, locks = 0, unlocks = 0, parkedCalls = 0;
  uint64_t parkedDeadline = 0;
  std::vector<std::string> lines;
  bool hasLock() { return c.lock; }
  int sysctl(int *level, size_t *bytes)
  {
    ++sysctls;
    if (c.rc == 0) {
      *level = c.level;
      *bytes = c.sizeOk ? sizeof(int) : sizeof(int) / 2;
    }
    return c.rc;
  }
  void lock() { ++locks; }
  void unlock() { ++unlocks; }
  uint64_t deadline() { return 1234; }
  bool hasTimer() { return c.timer; }
  void parked(Backing *, uint64_t d) { ++parkedCalls; parkedDeadline = d; }
  void emit(const char *line) { lines.emplace_back(line); }
};

// The condition of the code before the note (PianoVideo.cpp arenaFree at 7acb67bad), on a copy of the cache.
bool oracle(const Case &c, Backing *backing, ArenaCache<Backing> cache)
{
  if (!(backing && c.decay && c.lock && c.rc == 0 && c.sizeOk && c.level == int(PIANO_VM_PRESSURE_NORMAL))) return false;
  return c.timer && cache.park(backing, 1234);
}

std::string expectedNote(const Case &c)
{
  // What the gate saw: a value it never reached prints -1 (rc, level) or 0 (bytes, the later flags).
  const bool read = c.lock;
  const int rc = read ? c.rc : -1;
  const bool got = read && c.rc == 0;
  const int level = got ? c.level : -1;
  const size_t bytes = got ? (c.sizeOk ? sizeof(int) : sizeof(int) / 2) : 0;
  const bool passed = got && c.sizeOk && c.level == int(PIANO_VM_PRESSURE_NORMAL);
  char text[200];
  std::snprintf(text, sizeof text,
                "session arena park refused: decay 1 lock %u sysctl-rc %d level %d bytes %zu decay-call %u idle-held %u pressured %u",
                c.lock ? 1u : 0u, rc, level, bytes, passed && c.timer ? 1u : 0u, passed && c.idleHeld ? 1u : 0u,
                passed && c.pressured ? 1u : 0u);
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
    CHECK(env.lines.empty() && env.sysctls == 0 && env.locks == 0);
    return;
  }
  ++refusedCount;
  CHECK(env.lines.size() == 1);   // exactly one note per refusal
  CHECK(env.lines[0] == expectedNote(c));
  // The sysctl is read only when the lock exists, once; the cache lock is taken only after a NORMAL, whole read.
  CHECK(env.sysctls == (c.lock ? 1u : 0u));
}

void everyCombination()
{
  const int levels[] = {0, 1, 2, 3};
  for (int decay = 0; decay < 2; ++decay)
    for (int lock = 0; lock < 2; ++lock)
      for (int rc : {0, 1, 22})
        for (int sizeOk = 0; sizeOk < 2; ++sizeOk)
          for (int level : levels)
            for (int timer = 0; timer < 2; ++timer)
              for (int idleHeld = 0; idleHeld < 2; ++idleHeld)
                for (int pressured = 0; pressured < 2; ++pressured) {
                  const Case c{decay != 0, lock != 0, rc, sizeOk != 0, level, timer != 0, idleHeld != 0, pressured != 0};
                  one(c, true);
                  if (!decay) one(c, false);   // no backing: also the teardown path
                }
}

// The named inputs, one at a time: the refusal that each is, spelled out.
void named()
{
  Backing b;
  ArenaCache<Backing> cache;
  Case base{true, true, 0, true, int(PIANO_VM_PRESSURE_NORMAL), true, false, false};
  { Env e(base); CHECK(arenaPark(e, cache, &b, true) && e.lines.empty()); }   // a successful park: no note
  CHECK(cache.idle == &b);
  Backing c2;
  { Env e(base); CHECK(!arenaPark(e, cache, &c2, true)); CHECK(e.lines.size() == 1 && e.lines[0].find("idle-held 1") != std::string::npos); }
  CHECK(cache.detach() == &b);
  cache.pressure(0, 1);   // level != NORMAL latches pressured
  { Env e(base); CHECK(!arenaPark(e, cache, &c2, true)); CHECK(e.lines.size() == 1 && e.lines[0].find("pressured 1") != std::string::npos); }
  const char *line = "session arena park refused: decay 1 lock 1 sysctl-rc 0 level 0 bytes 4 decay-call 1 idle-held 0 pressured 1";
  CHECK(expectedNote(Case{true, true, 0, true, 0, true, false, true}) == line);
  Case rcBad = base; rcBad.rc = 22;
  { Env e(rcBad); ArenaCache<Backing> fresh; CHECK(!arenaPark(e, fresh, &b, true));
    CHECK(e.lines.size() == 1 && e.lines[0].find("sysctl-rc 22 level -1 bytes 0") != std::string::npos); }
  Case small = base; small.sizeOk = false;
  { Env e(small); ArenaCache<Backing> fresh; CHECK(!arenaPark(e, fresh, &b, true));
    CHECK(e.lines.size() == 1 && e.lines[0].find("bytes 2 ") != std::string::npos); }
  Case high = base; high.level = 2;
  { Env e(high); ArenaCache<Backing> fresh; CHECK(!arenaPark(e, fresh, &b, true));
    CHECK(e.lines.size() == 1 && e.lines[0].find("level 2 ") != std::string::npos); }
  Case noTimer = base; noTimer.timer = false;
  { Env e(noTimer); ArenaCache<Backing> fresh; CHECK(!arenaPark(e, fresh, &b, true));
    CHECK(e.lines.size() == 1 && e.lines[0].find("decay-call 0") != std::string::npos); }
  Case noLock = base; noLock.lock = false;
  { Env e(noLock); ArenaCache<Backing> fresh; CHECK(!arenaPark(e, fresh, &b, true));
    CHECK(e.lines.size() == 1 && e.lines[0].find("lock 0 sysctl-rc -1") != std::string::npos); }
  { Env e(base); ArenaCache<Backing> fresh; CHECK(!arenaPark(e, fresh, &b, false) && e.lines.empty()); }   // decay false: nothing new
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
  CHECK(occurrences(kext, "machdep.piano_vm_pressure_level") == 1 && occurrences(kext, "session arena park refused") == 0);   // the text is the helper's
}
}  // namespace

int main()
{
  everyCombination();
  named();
  kextWiring();
  CHECK(combos > 1000 && parkedCount > 0 && refusedCount > 0 && silent > 0);
  std::printf("arena park PASS: the park decision is unchanged for %u input combinations (%u parked, %u refused, %u teardown), "
              "each refusal of a decaying backing emits exactly one note naming its inputs, a park and the teardown path none (%u checks)\n",
              combos, parkedCount, refusedCount, silent, checks);
  return 0;
}
