// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of the secure-call lock protocol (package/include/PianoScmLock.h, docs/scm-lock.md):
//   - take/give: the word goes to the kext's tag and back; nested holds of one kext only count; the last give frees the word;
//   - waiting: a word held by another kext is waited for in 1 ms sleeps, reported at the first wait, every second and when it
//     comes free; the wait is recorded (contended, max_wait_ms);
//   - the bound: past bound_ms the waiter takes the word over (reported, counted), the old holder's give is then counted as lost
//     and leaves the word alone; an unbalanced give is counted and changes nothing; bad arguments are refused;
//   - the optional held callback: called under the hold mutex as 1 on the kext's first hold and 0 on its last give only (nested
//     takes/gives do not call it, an unbalanced give does not call it), released once on a lost give after a takeover, and
//     optional (NULL works);
//   - real threads: two kexts (their own tags and hold mutexes, one shared word), two threads each, every thread doing sequences
//     with nested calls inside and lone calls: never are both kexts inside at once, inside one kext both threads may be, the
//     word is free at the end, and every first hold has its last give (held is 0 or 1, never unbalanced).
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. scm_lock_host.cpp -o /tmp/scm_lock_host && /tmp/scm_lock_host
#include "PianoScmLock.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ------------------------------------------------------------------------------------------------- a single-threaded model
struct Event {
  uint32_t event, other, waited;
};
struct Model {
  volatile uint32_t *word = nullptr;
  uint32_t slept = 0;                        // total ms slept
  int mutexDepth = 0, mutexMax = 0;
  int held = 0, heldOn = 0, heldOff = 0;     // held: first holds minus last gives (0 or 1)
  int heldUnlocked = 0;                      // held calls made without the hold mutex
  std::vector<Event> events;
  std::function<void(uint32_t)> onSleep;     // what the other kext does meanwhile (by total ms slept)
  PianoScmLockOps ops{};
  PianoScmLock lock{};
  Model(volatile uint32_t *w, uint32_t tag, uint32_t bound = 0, volatile uint32_t *b = nullptr)
  {
    word = w;
    ops = {this,
           [](void *c, uint32_t ms) {
             auto *m = static_cast<Model *>(c);
             m->slept += ms;
             if (m->onSleep) m->onSleep(m->slept);
           },
           [](void *c) {
             auto *m = static_cast<Model *>(c);
             if (++m->mutexDepth > m->mutexMax) m->mutexMax = m->mutexDepth;
           },
           [](void *c) { --static_cast<Model *>(c)->mutexDepth; },
           [](void *c, int on) {
             auto *m = static_cast<Model *>(c);
             if (m->mutexDepth <= 0) m->heldUnlocked++;
             if (on) m->heldOn++;
             else m->heldOff++;
             m->held += on ? 1 : -1;
           },
           [](void *c, uint32_t e, uint32_t o, uint32_t w) { static_cast<Model *>(c)->events.push_back({e, o, w}); }};
    lock = {w, tag, bound, &ops, 0, 0, 0, 0, 0, 0, 0, b};
  }
};

static void testTakeGive()
{
  volatile uint32_t word = 0;
  Model a(&word, PianoScmTagA830);
  CHECK(piano_scm_lock_take(&a.lock) == PianoScmLockOk && word == PianoScmTagA830 && a.lock.holds == 1 && a.held == 1);
  CHECK(piano_scm_lock_take(&a.lock) == PianoScmLockOk && a.lock.holds == 2 && a.held == 1);   // a call inside the kext's own sequence
  piano_scm_lock_give(&a.lock);
  CHECK(word == PianoScmTagA830 && a.lock.holds == 1 && a.held == 1);
  piano_scm_lock_give(&a.lock);
  CHECK(word == 0 && a.lock.holds == 0 && a.lock.takes == 1 && a.held == 0);
  CHECK(a.heldOn == 1 && a.heldOff == 1 && a.heldUnlocked == 0);
  CHECK(a.slept == 0 && a.events.empty() && a.mutexDepth == 0 && a.mutexMax == 1);
  CHECK(piano_scm_lock_owner(&a.lock) == 0);
  // Unbalanced: counted, the word untouched (another kext's hold stays), no held release either.
  word = PianoScmTagPower;
  piano_scm_lock_give(&a.lock);
  CHECK(word == PianoScmTagPower && a.lock.unbalanced == 1 && a.events.size() == 1 && a.events[0].event == PianoScmLockUnbalanced);
  CHECK(a.held == 0 && a.heldOff == 1);
  // Bad arguments.
  CHECK(piano_scm_lock_take(nullptr) == PianoScmLockArgument);
  PianoScmLock bad = a.lock;
  bad.tag = 0;
  CHECK(piano_scm_lock_take(&bad) == PianoScmLockArgument);
  bad = a.lock;
  bad.word = nullptr;
  CHECK(piano_scm_lock_take(&bad) == PianoScmLockArgument);
  PianoScmLockOps noSleep = a.ops;
  noSleep.sleep_ms = nullptr;
  bad = a.lock;
  bad.ops = &noSleep;
  CHECK(piano_scm_lock_take(&bad) == PianoScmLockArgument);
  CHECK(a.held == 0 && a.heldOn == 1);
  piano_scm_lock_give(nullptr);   // no crash
}

// Taking it without a wait: free, or our own already; another kext's is left alone at once.
static void testTry()
{
  volatile uint32_t word = 0;
  Model a(&word, PianoScmTagA830), k(&word, PianoScmTagKeyboard);
  CHECK(piano_scm_lock_try(&k.lock) == 1 && word == PianoScmTagKeyboard && k.lock.holds == 1 && k.lock.takes == 1 && k.held == 1);
  CHECK(piano_scm_lock_try(&k.lock) == 1 && k.lock.holds == 2 && k.held == 1 && k.lock.takes == 1);
  CHECK(piano_scm_lock_try(&a.lock) == 0 && word == PianoScmTagKeyboard && !a.lock.holds && !a.held && !a.lock.contended);
  piano_scm_lock_give(&k.lock);
  piano_scm_lock_give(&k.lock);
  CHECK(word == 0 && k.held == 0 && k.heldOff == 1 && !k.lock.unbalanced);
  CHECK(piano_scm_lock_take(&a.lock) == PianoScmLockOk && piano_scm_lock_try(&k.lock) == 0 && word == PianoScmTagA830);
  piano_scm_lock_give(&a.lock);
  CHECK(!k.slept && !a.slept && k.events.empty() && a.events.empty() && !k.mutexDepth && !k.heldUnlocked);
  PianoScmLock bad = k.lock;
  bad.tag = 0;
  CHECK(!piano_scm_lock_try(nullptr) && !piano_scm_lock_try(&bad) && word == 0);
}

// The optional held callback: 1 on the kext's first hold, 0 on its last give, both under the hold mutex; nested holds only count;
// a lost give after a takeover still releases the old holder's hold; a take that still finds its own tag holds once; NULL works.
static void testHeld()
{
  volatile uint32_t word = 0;
  Model a(&word, PianoScmTagA830);
  CHECK(a.held == 0 && a.heldOn == 0 && a.heldOff == 0);
  CHECK(piano_scm_lock_take(&a.lock) == PianoScmLockOk && a.lock.holds == 1 && a.held == 1 && a.heldOn == 1);
  CHECK(piano_scm_lock_take(&a.lock) == PianoScmLockOk && a.lock.holds == 2 && a.held == 1 && a.heldOn == 1);
  piano_scm_lock_give(&a.lock);
  CHECK(word == PianoScmTagA830 && a.lock.holds == 1 && a.held == 1 && a.heldOff == 0);
  piano_scm_lock_give(&a.lock);
  CHECK(word == 0 && a.lock.holds == 0 && a.held == 0 && a.heldOff == 1);
  piano_scm_lock_give(&a.lock);   // unbalanced: no extra release
  CHECK(a.lock.unbalanced == 1 && a.held == 0 && a.heldOff == 1);
  CHECK(a.heldUnlocked == 0 && a.mutexDepth == 0);
  // Take-over: the old holder's lost give releases its hold, the taker keeps its own until its last give.
  word = 0;
  Model oldHold(&word, PianoScmTagA830);
  Model taker(&word, PianoScmTagPower, 50);
  CHECK(piano_scm_lock_take(&oldHold.lock) == PianoScmLockOk && oldHold.held == 1);
  CHECK(piano_scm_lock_take(&taker.lock) == PianoScmLockTakenOver && taker.lock.holds == 1 && taker.held == 1 && oldHold.held == 1);
  piano_scm_lock_give(&oldHold.lock);
  CHECK(word == PianoScmTagPower && oldHold.lock.lost == 1 && oldHold.held == 0 && oldHold.heldOff == 1);
  CHECK(taker.held == 1 && taker.heldOff == 0);
  piano_scm_lock_give(&taker.lock);
  CHECK(word == 0 && taker.held == 0 && taker.heldOff == 1);
  CHECK(oldHold.heldUnlocked == 0 && taker.heldUnlocked == 0);
  // The other give order: the taker gives first, then the old holder's lost give releases its hold.
  word = 0;
  Model old2(&word, PianoScmTagA830);
  Model taker2(&word, PianoScmTagVideo, 50);
  CHECK(piano_scm_lock_take(&old2.lock) == PianoScmLockOk && old2.held == 1);
  CHECK(piano_scm_lock_take(&taker2.lock) == PianoScmLockTakenOver && taker2.held == 1);
  piano_scm_lock_give(&taker2.lock);
  CHECK(word == 0 && taker2.held == 0 && old2.held == 1);
  piano_scm_lock_give(&old2.lock);
  CHECK(word == 0 && old2.lock.lost == 1 && old2.held == 0 && old2.heldOff == 1);
  // A take that finds its own tag holds once and releases on its give.
  word = PianoScmTagA830;
  Model own(&word, PianoScmTagA830);
  CHECK(piano_scm_lock_take(&own.lock) == PianoScmLockOk && own.lock.holds == 1 && own.held == 1 && own.heldOn == 1);
  piano_scm_lock_give(&own.lock);
  CHECK(word == 0 && own.lock.holds == 0 && own.held == 0 && own.heldOff == 1);
  // The callback is optional.
  PianoScmLockOps noHeld = a.ops;
  noHeld.held = nullptr;
  PianoScmLock l2 = {&word, PianoScmTagVideo, 0, &noHeld, 0, 0, 0, 0, 0, 0, 0, nullptr};
  CHECK(piano_scm_lock_take(&l2) == PianoScmLockOk && word == PianoScmTagVideo && l2.holds == 1);
  piano_scm_lock_give(&l2);
  CHECK(word == 0 && l2.holds == 0 && a.heldOn == 1 && a.heldOff == 1);
}

static void testWait()
{
  volatile uint32_t word = PianoScmTagPower;   // the DSP's PAS sequence holds it
  Model v(&word, PianoScmTagVideo);
  v.onSleep = [&](uint32_t ms) {
    if (ms == 2500) word = 0;   // PianoPower gives it back after 2.5 s
  };
  CHECK(piano_scm_lock_take(&v.lock) == PianoScmLockOk);
  CHECK(word == PianoScmTagVideo && v.slept == 2500 && v.lock.contended == 1 && v.lock.max_wait_ms == 2500 && v.held == 1);
  // Reported: the first wait, at 1 s and 2 s, and the end.
  CHECK(v.events.size() == 4);
  if (v.events.size() == 4) {
    CHECK(v.events[0].event == PianoScmLockWaiting && v.events[0].other == PianoScmTagPower && v.events[0].waited == 0);
    CHECK(v.events[1].event == PianoScmLockStillWaiting && v.events[1].waited == 1000);
    CHECK(v.events[2].event == PianoScmLockStillWaiting && v.events[2].waited == 2000);
    CHECK(v.events[3].event == PianoScmLockGot && v.events[3].other == PianoScmTagPower && v.events[3].waited == 2500);
  }
  CHECK(v.mutexDepth == 1 || v.mutexDepth == 0);
  CHECK(v.mutexDepth == 0);   // the hold mutex is back
  piano_scm_lock_give(&v.lock);
  CHECK(word == 0 && v.held == 0 && v.heldOff == 1);
  // A word that changes owner while we wait is still waited for (another kext took it in between).
  word = PianoScmTagA830;
  Model p(&word, PianoScmTagPower);
  p.onSleep = [&](uint32_t ms) {
    if (ms == 10) word = PianoScmTagVideo;
    if (ms == 20) word = 0;
  };
  CHECK(piano_scm_lock_take(&p.lock) == PianoScmLockOk && p.slept == 20 && word == PianoScmTagPower && p.held == 1);
  CHECK(!p.events.empty() && p.events.back().event == PianoScmLockGot && p.events.back().other == PianoScmTagVideo);
  piano_scm_lock_give(&p.lock);
  CHECK(word == 0 && p.held == 0 && p.heldOff == 1);
}

static void testBound()
{
  // A830 leaks the word (never gives it back); PianoPower takes it over after 50 ms.
  volatile uint32_t word = 0;
  Model a(&word, PianoScmTagA830);
  CHECK(piano_scm_lock_take(&a.lock) == PianoScmLockOk && a.held == 1);
  Model p(&word, PianoScmTagPower, 50);
  CHECK(piano_scm_lock_take(&p.lock) == PianoScmLockTakenOver);
  CHECK(word == PianoScmTagPower && p.slept == 50 && p.lock.taken_over == 1 && p.lock.holds == 1 && p.held == 1);
  CHECK(!p.events.empty() && p.events.back().event == PianoScmLockTookOver && p.events.back().other == PianoScmTagA830 &&
        p.events.back().waited == 50);
  // The old holder (A830, one hold) gives back: counted as lost, our hold stays, its latency hold is released.
  piano_scm_lock_give(&a.lock);
  CHECK(word == PianoScmTagPower && a.lock.lost == 1 && a.lock.holds == 0 && a.held == 0 && a.heldOff == 1);
  CHECK(p.held == 1 && p.heldOff == 0);
  CHECK(!a.events.empty() && a.events.back().event == PianoScmLockLost && a.events.back().other == PianoScmTagPower);
  piano_scm_lock_give(&p.lock);
  CHECK(word == 0 && p.held == 0 && p.heldOff == 1);
  // The default bound is 30 s.
  word = PianoScmTagVideo;
  Model d(&word, PianoScmTagA830);
  CHECK(piano_scm_lock_take(&d.lock) == PianoScmLockTakenOver && d.slept == PianoScmLockDefaultBoundMs && d.held == 1);
  unsigned still = 0;
  for (const Event &e : d.events) still += e.event == PianoScmLockStillWaiting;
  CHECK(still == PianoScmLockDefaultBoundMs / PianoScmLockReportMs - 1);
  piano_scm_lock_give(&d.lock);
  CHECK(word == 0 && d.held == 0 && d.heldOff == 1);
}

// F4: the bound is "30 s without a beat" (or a change of owner). A holder that is alive inside an unbounded secure call
// (INTERRUPTED resumes or a WAITQ wait: Sm8750Scm's alive op calls piano_scm_lock_beat) is never taken over.
static void testBeat()
{
  // A holder that beats every second for 120 s of fake time is never taken over; the waiter gets the lock at release.
  volatile uint32_t word = PianoScmTagPower, beat = 0;
  Model v(&word, PianoScmTagVideo, 0, &beat);
  v.onSleep = [&](uint32_t ms) {
    if (ms % 1000 == 0 && ms <= 120000) {
      beat = beat + 1;
      if (ms == 120000) word = 0;   // the holder gives it back at 120 s, after its last beat
    }
  };
  CHECK(piano_scm_lock_take(&v.lock) == PianoScmLockOk);
  CHECK(word == PianoScmTagVideo && v.slept == 120000 && v.lock.taken_over == 0 && v.lock.max_wait_ms == 120000 && v.held == 1);
  CHECK(!v.events.empty() && v.events.back().event == PianoScmLockGot && v.events.back().other == PianoScmTagPower &&
        v.events.back().waited == 120000);
  piano_scm_lock_give(&v.lock);
  CHECK(word == 0 && v.held == 0 && v.heldOff == 1);
  // A holder that beats for 5 s and then stops is taken over 30 s after its LAST beat (slept = 35000), reported as today.
  word = PianoScmTagA830;
  beat = 0;
  Model s(&word, PianoScmTagPower, 0, &beat);
  s.onSleep = [&](uint32_t ms) {
    if (ms % 1000 == 0 && ms <= 5000) beat = beat + 1;
  };
  CHECK(piano_scm_lock_take(&s.lock) == PianoScmLockTakenOver);
  CHECK(word == PianoScmTagPower && s.slept == 35000 && s.lock.taken_over == 1 && s.held == 1);
  CHECK(!s.events.empty() && s.events.back().event == PianoScmLockTookOver && s.events.back().other == PianoScmTagA830 &&
        s.events.back().waited == 35000);
  piano_scm_lock_give(&s.lock);
  CHECK(word == 0 && s.held == 0 && s.heldOff == 1);
  // The beat only moves while the kext owns the word.
  word = PianoScmTagVideo;
  beat = 7;
  Model a(&word, PianoScmTagA830, 0, &beat);
  piano_scm_lock_beat(&a.lock);
  CHECK(beat == 7);
  word = PianoScmTagA830;
  beat = 9;
  piano_scm_lock_beat(&a.lock);
  CHECK(beat == 10);
  piano_scm_lock_beat(nullptr);
  CHECK(beat == 10);
}

// ---------------------------------------------------------------------------------------------------------------- threads
struct Kext {
  std::mutex mutex;
  PianoScmLockOps ops{};
  PianoScmLock lock{};
  std::atomic<int> inside{0};
  std::atomic<int> held{0}, heldOn{0}, heldOff{0}, badHeld{0};
};

static void testThreads()
{
  volatile uint32_t word = 0;
  Kext kexts[2];
  const uint32_t tags[2] = {PianoScmTagA830, PianoScmTagPower};
  for (unsigned i = 0; i < 2; ++i) {
    kexts[i].ops = {&kexts[i],
                    [](void *, uint32_t ms) { std::this_thread::sleep_for(std::chrono::microseconds(100 * ms)); },
                    [](void *c) { static_cast<Kext *>(c)->mutex.lock(); },
                    [](void *c) { static_cast<Kext *>(c)->mutex.unlock(); },
                    [](void *c, int on) {
                      auto *k = static_cast<Kext *>(c);
                      if (on) k->heldOn++;
                      else k->heldOff++;
                      const int now = on ? k->held.fetch_add(1) + 1 : k->held.fetch_sub(1) - 1;
                      if (now < 0 || now > 1) k->badHeld++;
                    },
                    nullptr};
    kexts[i].lock = {&word, tags[i], 0, &kexts[i].ops, 0, 0, 0, 0, 0, 0, 0, nullptr};
  }
  std::atomic<int> overlaps{0}, sameKext{0}, notOwner{0};
  auto enter = [&](unsigned k) {
    piano_scm_lock_take(&kexts[k].lock);
    if (word != tags[k]) notOwner++;
    if (kexts[k].inside.fetch_add(1) > 0) sameKext++;   // allowed: the kext's other thread
    if (kexts[1 - k].inside.load()) overlaps++;
  };
  auto leave = [&](unsigned k) {
    kexts[k].inside.fetch_sub(1);
    piano_scm_lock_give(&kexts[k].lock);
  };
  auto pause = [] { std::this_thread::sleep_for(std::chrono::microseconds(20)); };
  auto worker = [&](unsigned k, unsigned seed) {
    for (unsigned i = 0; i < 300; ++i) {
      if ((i + seed) % 3 == 0) {   // a sequence: one take around three nested calls
        enter(k);
        for (unsigned c = 0; c < 3; ++c) {
          enter(k);
          pause();
          leave(k);
        }
        leave(k);
      } else {                      // a lone call
        enter(k);
        pause();
        leave(k);
      }
      pause();                      // outside: the other kext's turn
    }
  };
  // One thread per kext (every take contends with the other kext), then two per kext (calls of one kext overlap inside it).
  for (unsigned perKext : {1u, 2u}) {
    std::vector<std::thread> threads;
    for (unsigned k = 0; k < 2; ++k)
      for (unsigned t = 0; t < perKext; ++t) threads.emplace_back(worker, k, t);
    for (auto &t : threads) t.join();
  }
  CHECK(kexts[0].lock.contended + kexts[1].lock.contended > 0);
  CHECK(overlaps == 0);
  CHECK(notOwner == 0);
  CHECK(word == 0 && kexts[0].lock.holds == 0 && kexts[1].lock.holds == 0);
  CHECK(kexts[0].lock.taken_over == 0 && kexts[1].lock.taken_over == 0 && kexts[0].lock.lost == 0 && kexts[1].lock.lost == 0);
  CHECK(kexts[0].lock.unbalanced == 0 && kexts[1].lock.unbalanced == 0);
  for (unsigned i = 0; i < 2; ++i) {
    CHECK(kexts[i].held == 0 && kexts[i].badHeld == 0);
    CHECK(kexts[i].heldOn > 0 && kexts[i].heldOn == kexts[i].heldOff);
  }
  std::printf("  threads: %u + %u takes, %u + %u contended, max wait %u/%u ms, %d nested in-kext overlaps (allowed)\n",
              kexts[0].lock.takes, kexts[1].lock.takes, kexts[0].lock.contended, kexts[1].lock.contended, kexts[0].lock.max_wait_ms,
              kexts[1].lock.max_wait_ms, sameKext.load());
}

int main()
{
  testTakeGive();
  testTry();
  testHeld();
  testWait();
  testBound();
  testBeat();
  testThreads();
  if (failures) {
    std::printf("PianoScmLock host tests: %d failed\n", failures);
    return 1;
  }
  std::printf("PianoScmLock host tests: all passed\n");
  return 0;
}
