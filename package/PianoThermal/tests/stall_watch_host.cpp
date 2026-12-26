// SPDX-License-Identifier: GPL-2.0-or-later
// StallWatch.h on its own: the limits and when a callback looks, one look at a time, the stage and the record. What the watch does to
// the clusters is in thermal_stall.cpp.
#include "StallWatch.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>

using namespace pianothermal::stall;

namespace {
unsigned checks;
void check(bool ok, const char *what, int line)
{
  ++checks;
  if (ok) return;
  std::printf("stall_watch_host: line %d: %s\n", line, what);
  std::exit(1);
}
#define CHECK(x) check(x, #x, __LINE__)

constexpr uint64_t kMs = 19200;   // the tablets' 19.2 MHz timebase
constexpr uint64_t T = 1000000 * kMs;

void limits()
{
  Watch w;
  w.configure(kMs);
  CHECK(!w.late(T));                                   // before the first pass has ended
  w.pull(T, Pace::hot);
  CHECK(!w.late(T + 1000 * kMs));
  const struct { Pace pace; uint32_t look, limit; } all[] = {{Pace::rest, 2000, 2000}, {Pace::load, 150, 150}, {Pace::hot, 25, 75}};
  for (const auto &p : all) {
    w.settle(T, p.pace);
    CHECK(!w.late(T + p.look * kMs - 4));
    CHECK(w.late(T + p.look * kMs + 4));
    const auto due = w.due();
    CHECK(due.pace == p.pace && due.at - due.from == p.limit * kMs && T - due.from < 4);
  }
  // The pace is in the word's two low bits: a look is up to 3 ticks (0.2 us) off.
  for (uint64_t i = 0; i < 8; ++i) {
    w.settle(T + i, Pace::load);
    CHECK(!w.late(T + i + 150 * kMs - 4) && w.late(T + i + 150 * kMs + 4));
  }
  CHECK(w.settle(T + 5000 * kMs, Pace::none).pace == Pace::load);   // what the ended pass was due by
  CHECK(!w.late(~0ull) && w.due().pace == Pace::none);              // parked
}

void forward()
{
  Watch w;
  w.configure(kMs);
  w.settle(T, Pace::rest);
  w.pull(T + 500 * kMs, Pace::load);
  CHECK(w.due().pace == Pace::load && w.late(T + 650 * kMs + 4) && !w.late(T + 650 * kMs - 4));
  w.pull(T + 510 * kMs, Pace::load);                   // a later event does not put it off
  CHECK(w.late(T + 650 * kMs + 4));
  w.pull(T + 520 * kMs, Pace::hot);
  CHECK(w.due().pace == Pace::hot && w.due().at <= T + 595 * kMs);
  w.pull(T + 530 * kMs, Pace::rest);
  CHECK(w.due().pace == Pace::hot);
}

void looks()
{
  Watch w;
  w.configure(kMs);
  w.settle(T, Pace::load);
  CHECK(!w.claim(T + 100 * kMs));                      // not late
  const uint64_t at = T + 151 * kMs;
  w.settle(T, Pace::load);
  CHECK(w.claim(at) && !w.claim(at) && !w.claim(at + 4 * kMs) && w.claim(at + 5 * kMs));
  w.lookAgain(at, kAgainMs);
  CHECK(!w.claim(at + 74 * kMs) && w.claim(at + 75 * kMs));
  CHECK(w.firstAct() && !w.firstAct());
  w.settle(at + 100 * kMs, Pace::load);                // the next stall is a new one
  CHECK(!w.claim(at + 200 * kMs) && w.claim(at + 251 * kMs) && w.firstAct());
  CHECK(!w.holding());
  w.hold(true);
  w.settle(at, Pace::none);
  CHECK(w.holding());                                  // only the thread's fresh readings end it (cpuPauseScheduler)

  Look look;
  CHECK(look.begin(T, 10 * kMs) && !look.begin(T + kMs, 10 * kMs) && !look.blind());
  look.end();
  CHECK(look.begin(T + 2 * kMs, 10 * kMs) && !look.blind());
  CHECK(look.begin(T + 13 * kMs, 10 * kMs) && look.blind());   // the last one never came back
  look.end();
  CHECK(look.blind());

  // Many cores at the same instant: one looks.
  for (unsigned round = 0; round < 200; ++round) {
    w.settle(T, Pace::load);
    std::atomic<unsigned> in{0}, acts{0};
    std::thread cores[4];
    for (auto &c : cores) c = std::thread([&] { if (w.claim(at)) { ++in; if (w.firstAct()) ++acts; } });
    for (auto &c : cores) c.join();
    CHECK(in == 1 && acts == 1);
  }
}

void stages()
{
  Stages s;
  s.mark(Stage::top, T);
  s.restart();
  s.mark(Stage::sweep, T + 1 * kMs);
  CHECK(s.now() == Stage::sweep && s.since() == T + 1 * kMs);
  s.mark(Stage::mailbox, T + 2 * kMs);
  s.mark(Stage::resume, T + 3000 * kMs);
  s.end(T + 3001 * kMs);
  CHECK(s.longest() == Stage::mailbox);
  s.restart();
  s.mark(Stage::wait, T + 3002 * kMs);
  s.from(T + 3100 * kMs);                              // the wait's own length does not count
  s.end(T + 3101 * kMs);
  CHECK(s.longest() == Stage::resume || s.longest() == Stage::wait);
  for (unsigned i = 0; i <= unsigned(Stage::settle); ++i) CHECK(stageName(Stage(i))[0] != '?');
  CHECK(!sensorsFree(Stage::sweep) && !sensorsFree(Stage::windows) && sensorsFree(Stage::mailbox) && sensorsFree(Stage::wait));
}

void record()
{
  static Record r;
  static Record::Copy c;
  CHECK(r.copy(c) && !c.kept && !c.over);
  r.pass(Pace::load, 60);
  r.pass(Pace::hot, 40);
  r.pass(Pace::rest, 1000);
  for (uint32_t i = 1; i <= 11; ++i) CHECK(r.add({.upMs = i, .ms = i * 100}, i != 3));
  CHECK(r.copy(c) && c.kept == 8 && c.over == 10 && c.longestLoadMs == 60 && c.longestRestMs == 1000);
  for (unsigned i = 0; i < 8; ++i) CHECK(c.gaps[i].upMs == 11 - i && c.gaps[i].ms == (11 - i) * 100);
  CHECK(Record::shown(20) && !Record::shown(21) && Record::shown(100));
}
}  // namespace

int main()
{
  limits();
  forward();
  looks();
  stages();
  record();
  std::printf("stall_watch_host: %u checks passed\n", checks);
}
