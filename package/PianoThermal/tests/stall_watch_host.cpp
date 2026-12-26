// SPDX-License-Identifier: GPL-2.0-or-later
// StallWatch.h on its own: the due word and what may change it, one look at a time, the places, the core's answer and the record.
// What the watch does to the clusters is in thermal_stall.cpp.
#include "StallWatch.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
constexpr uint64_t T = 1000000 * kMs, kStep = 256;   // the word's own steps

void limits()
{
  Watch w;
  w.configure(kMs);
  CHECK(!w.late(T));                                   // before the first pass has ended
  w.pull(T, Pace::hot);
  CHECK(!w.late(T + 1000 * kMs));
  const struct { Pace pace; uint32_t limit; } all[] = {{Pace::rest, 2000}, {Pace::load, 150}, {Pace::hot, 75}};
  for (const auto &p : all) {
    w.begin(0);
    w.settle(T, p.pace);
    CHECK(!w.late(T + p.limit * kMs) && w.late(T + p.limit * kMs + kStep));
    CHECK(w.due().pace == p.pace && w.passEnd() == T && !w.due().held && !w.due().seen);
  }
  // From the pass's begin; a quarter of the limit at the least.
  const struct { uint32_t length, due; } ends[] = {{0, 75}, {7, 75}, {56, 75}, {60, 78}, {3000, 3018}};
  for (const auto &e : ends) {
    w.begin(T);
    w.settle(T + e.length * kMs, Pace::hot);
    CHECK(!w.late(T + e.due * kMs) && w.late(T + (e.due + 1) * kMs));
  }
  w.begin(0);
  w.settle(T, Pace::load);
  const auto was = w.settle(T + 5000 * kMs, Pace::none);
  CHECK(was.pace == Pace::hot || was.pace == Pace::load);
  CHECK(was.since == T);                               // the end of the pass before
  CHECK(!w.late(~0ull >> 8) && w.due().pace == Pace::none && !w.due().at);   // parked
  w.pull(T, Pace::hot);
  CHECK(!w.due().at);
}

// An event raises the pace and never puts the time off, whatever is left of the limit; and it outlives the end of a pass it came in.
void events()
{
  Watch w;
  w.configure(kMs);
  const auto rest = [&] { w.begin(0), w.settle(T, Pace::rest); };
  rest();
  w.pull(T + 500 * kMs, Pace::load);
  CHECK(w.due().pace == Pace::load && w.late(T + 650 * kMs + kStep) && !w.late(T + 650 * kMs));
  w.pull(T + 510 * kMs, Pace::load);                   // a later one does not put it off
  CHECK(w.late(T + 650 * kMs + kStep));
  w.pull(T + 520 * kMs, Pace::hot);
  CHECK(w.due().pace == Pace::hot && w.due().at <= T + 595 * kMs + kStep);
  w.pull(T + 530 * kMs, Pace::rest);
  CHECK(w.due().pace == Pace::hot);

  rest();
  w.pull(T + 1900 * kMs, Pace::load);                  // 100 ms are left: they stay
  CHECK(w.due().pace == Pace::load && w.late(T + 2000 * kMs + kStep));
  rest();
  w.pull(T + 5000 * kMs, Pace::hot);                   // over already
  CHECK(w.due().pace == Pace::hot && w.late(T + 2000 * kMs + kStep));
  CHECK(w.settle(T + 6000 * kMs, Pace::rest).since == T);

  rest();
  w.pull(T + 100 * kMs, Pace::load);
  w.begin(0);                                          // seen by the pass that begins now
  w.settle(T + 101 * kMs, Pace::rest);
  CHECK(w.due().pace == Pace::rest);
  w.begin(0);
  w.pull(T + 200 * kMs, Pace::hot);                    // too late for this one
  w.settle(T + 201 * kMs, Pace::rest);
  CHECK(w.due().pace == Pace::hot && w.late(T + 276 * kMs + kStep));
  w.settle(T + 202 * kMs, Pace::rest);                 // ... until a pass has begun after it
  CHECK(w.due().pace == Pace::hot);
  w.begin(0);
  w.settle(T + 203 * kMs, Pace::rest);
  CHECK(w.due().pace == Pace::rest);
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
  w.lookAgain(w.due(), at, kAgainMs);
  CHECK(!w.claim(at + 74 * kMs) && w.claim(at + 75 * kMs));
  const auto due = w.due();
  CHECK(w.mark(due, Watch::kHeld) == Watch::Marked::first && w.mark(due, Watch::kHeld) == Watch::Marked::again);
  CHECK(w.mark(due, Watch::kSeen) == Watch::Marked::first && w.due().held && w.due().seen);
  w.pull(at, Pace::hot);
  CHECK(w.due().held && w.due().seen && w.due().pace == Pace::hot && w.due().pass == due.pass);
  w.begin(0);
  const auto was = w.settle(at + 100 * kMs, Pace::load);
  CHECK(was.held && was.seen && !w.due().held && !w.due().seen);
  CHECK(w.mark(due, Watch::kHeld) == Watch::Marked::gone);   // the callback of the stall before
  CHECK(!w.due().held);
  w.lookAgain(due, at + 200 * kMs, kAgainMs);          // it does not put off the look at the next pass
  CHECK(!w.claim(at + 200 * kMs) && w.claim(at + 251 * kMs));   // the next stall is a new one
  CHECK(w.mark(w.due(), Watch::kHeld) == Watch::Marked::first);
  CHECK(!w.holding());
  w.hold(0, true);
  w.hold(1, true);
  w.hold(0, false);
  w.settle(at, Pace::none);
  CHECK(w.holding());                                  // only the thread's fresh readings end it (cpuPauseScheduler)
  w.hold(1, false);
  CHECK(!w.holding());

  Look look;
  CHECK(look.begin(T, 10 * kMs) && !look.begin(T + kMs, 10 * kMs) && !look.blind());
  look.end();
  CHECK(look.begin(T + 2 * kMs, 10 * kMs) && !look.blind());
  CHECK(look.begin(T + 13 * kMs, 10 * kMs) && look.blind());   // the last one never came back
  look.end();
  CHECK(look.blind());
}

// Several cores at the same instant: one looks; and no event is lost between a pass's begin and its settle.
void races()
{
  Watch w;
  w.configure(kMs);
  const uint64_t at = T + 151 * kMs;
  for (unsigned round = 0; round < 200; ++round) {
    w.begin(0);
    w.settle(T, Pace::load);
    std::atomic<unsigned> in{0}, first{0};
    std::thread cores[4];
    for (auto &c : cores)
      c = std::thread([&] {
        if (!w.claim(at)) return;
        ++in;
        if (w.mark(w.due(), Watch::kHeld) == Watch::Marked::first) ++first;
      });
    for (auto &c : cores) c.join();
    CHECK(in == 1 && first == 1);

    w.begin(0);
    std::thread pass([&] { w.settle(at, Pace::rest); });
    std::thread irq([&] { w.pull(at, Pace::hot); });
    std::thread load([&] { w.pull(at, Pace::load); });
    pass.join(), irq.join(), load.join();
    CHECK(w.due().pace == Pace::hot && w.late(at + 75 * kMs + kStep));
  }
}

void places()
{
  Stages s;
  s.mark(Stage::work, T);
  s.restart();
  s.mark(place(Stage::sweep, 2), T + 1 * kMs);
  CHECK(stageOf(s.now()) == Stage::sweep && partOf(s.now()) == 2 && s.since() == T + 1 * kMs);
  s.mark(place(Stage::mailbox, 1), T + 2 * kMs);
  s.mark(Stage::resume, T + 3000 * kMs);
  s.end(T + 3001 * kMs);
  CHECK(!std::strcmp(PlaceText(s.longest()).s, "mailbox.1"));
  s.restart();
  s.mark(Stage::wait, T + 3002 * kMs);
  s.from(T + 3100 * kMs);                              // the wait's own length does not count
  s.end(T + 3101 * kMs);
  CHECK(stageOf(s.longest()) == Stage::resume || stageOf(s.longest()) == Stage::wait);
  for (unsigned i = 0; i < kStages; ++i) {
    CHECK(stageName(Stage(i))[0] != '?' && partOf(place(Stage(i))) == -1 && stageOf(place(Stage(i), 3)) == Stage(i));
    CHECK(std::strlen(PlaceText(place(Stage(i), 3)).s) == std::strlen(stageName(Stage(i))) + 2);
  }
  CHECK(!std::strcmp(PlaceText(place(Stage::wait)).s, "wait") && stageName(Stage(kStages))[0] == '?');
  CHECK(!sensorsFree(Stage::sweep) && !sensorsFree(Stage::windows) && !sensorsFree(Stage::thresholds) && sensorsFree(Stage::mailbox) &&
        sensorsFree(Stage::wait));
}

void answers()
{
  constexpr uint64_t patience = kAnswerMs * kMs;
  Probe p;
  p.restart();
  CHECK(p.core() == -1 && p.answer() == Answer::none);
  CHECK(!p.look(T, -1, 0, false, patience) && p.core() == -1 && p.answer() == Answer::none);
  CHECK(p.look(T, 6, 100, false, patience) && p.core() == 6 && p.answer() == Answer::none);        // asked
  CHECK(!p.look(T + 1 * kMs, 6, 100, false, patience) && p.answer() == Answer::none);              // too soon to say
  CHECK(p.look(T + 2 * kMs, 6, 101, false, patience) && p.answer() == Answer::yes);                // and asked again
  CHECK(p.look(T + 77 * kMs, 6, 101, false, patience) && p.answer() == Answer::no);                // it has stopped to answer
  CHECK(p.look(T + 152 * kMs, 6, 102, false, patience) && p.answer() == Answer::no);                // it takes them again: it had stopped
  CHECK(!p.look(T + 153 * kMs, 6, 102, true, patience) && p.answer() == Answer::no);
  CHECK(p.look(T + 160 * kMs, 7, 500, false, patience) && p.core() == 7 && p.answer() == Answer::none);   // on another core
  CHECK(!p.look(T + 161 * kMs, 7, 500, true, patience) && p.answer() == Answer::yes);              // the look runs on it
  CHECK(p.look(T + 170 * kMs, 7, 500, false, patience) && p.answer() == Answer::yes);
  CHECK(!p.look(T + 180 * kMs, -1, 0, false, patience) && p.core() == -1);
}

void record()
{
  static Record r;
  static Record::Copy c;
  CHECK(r.copy(c) && !c.kept && !c.over);
  r.pass(0, 60);
  r.pass(0, 40);
  r.pass(1000, 30);
  for (uint32_t i = 1; i <= 11; ++i) {
    Gap g;
    g.upMs = i;
    g.ms = i * 100;
    CHECK(r.add(g));
  }
  CHECK(r.copy(c) && c.kept == 8 && c.over == 11 && c.longestLoadMs == 60 && c.longestRestMs == 1000);
  for (unsigned i = 0; i < 8; ++i) CHECK(c.gaps[i].upMs == 11 - i && c.gaps[i].ms == (11 - i) * 100);
  CHECK(Record::shown(20) && !Record::shown(21) && Record::shown(100));
}
void interrupts()
{
  static IrqCount c;
  static uint64_t dev[1020];
  volatile uint32_t timer[8] = {}, signals[8] = {};
  const auto read = [](uint32_t id) { return dev[id]; };
  const auto since = [&](uint32_t event, uint64_t now, int core) { return c.since(event, now, 24000, core, read, timer, signals); };
  CHECK(!since(0, 100, 0).ms && !since(1, 100, 0).ms);   // not begun
  dev[32] = 7, dev[1019] = 0xffffffffull, dev[400] = 50;
  timer[3] = 0xfffffff0u;
  c.begin(1, 24000, read, timer, signals);
  Irqs n = since(1, 24001, -1);
  CHECK(n.ms == 1 && !n.count && !n.top && !n.others);
  dev[1019] += 90, dev[400] += 40, dev[32] += 2;
  timer[3] = 4;
  signals[3] = 4;
  timer[0] = 9;
  n = since(1, 24000 * 11, 3);
  CHECK(n.ms == 10 && n.top == 1019 && n.count == 90 && n.others == 42 && n.timer == 20 && n.signals == 4);
  CHECK(since(1, 24000 * 11, -1).timer == 9);          // on no core: the boot core's
  CHECK(!since(2, 24000 * 11, 3).ms);                  // another late pass
  c.begin(2, 24000 * 11, read, timer, signals);
  CHECK(!since(1, 24000 * 12, 3).ms && since(2, 24000 * 12, 3).ms == 1 && !since(2, 24000 * 12, 3).count);
}
}  // namespace

int main()
{
  limits();
  events();
  looks();
  races();
  places();
  answers();
  record();
  interrupts();
  std::printf("stall_watch_host: %u checks passed\n", checks);
}
