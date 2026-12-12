// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of UsbcPresence.h: the USB-C presence word PianoUsbHost publishes (the tracker: a detach only once an empty port stood
// kConfirmMs on committed status, a bouncing or held read counts nothing), its publication's validity, the override words, and the
// device-side follower's safety properties over random sequences: never a clear without a current word that reads empty now, never
// while a host drives the bus, never while not writable, at most one clear per detach, the override set again as soon as the port
// is in use or not known. The gadget-level scenarios (the NCM link live, the re-arm, the budgets) are in usb_gadget_host.cpp.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined -I.. usbc_presence_host.cpp -o /tmp/usbc_presence_host
#include "UsbcPresence.h"
#include <cstdio>
#include <random>

using namespace pianousb;
static int failures;
static unsigned checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

using P = UsbcPresence;

static void testWord()
{
  CHECK(P::state(0) == P::kUnknown && P::detaches(0) == 0 && !P::empty(0));
  CHECK(P::empty(7u << 2 | P::kEmpty) && P::detaches(7u << 2 | P::kEmpty) == 7);
  CHECK(!P::empty(7u << 2 | P::kPartner) && !P::empty(7u << 2 | P::kUnknown));
  UsbcPresenceBlock b{P::kVersion, 1u << 2 | P::kEmpty, 1000};
  CHECK(presenceCurrent(b, 0) && presenceCurrent(b, 1000) && !presenceCurrent(b, 1001));
  b.version = 2;
  CHECK(!presenceCurrent(b, 0));   // another layout is not read
  const SessionWords on = sessionWords(0x00010000u, 0x00000100u, true);
  CHECK(on.hs == (0x00010000u | 1u << 20 | 1u << 28) && on.ss == (0x00000100u | 1u << 24) && sessionOverrideOn(on.hs, on.ss));
  const SessionWords off = sessionWords(on.hs, on.ss, false);
  CHECK(off.hs == 0x00010000u && off.ss == 0x00000100u && !sessionOverrideOn(off.hs, off.ss));
  CHECK(!sessionOverrideOn(on.hs, off.ss) && !sessionOverrideOn(off.hs, on.ss));
}

static void testTracker()
{
  const uint64_t C = UsbcPresenceTracker::kConfirmMs;
  {   // boot: nothing known, then a partner: no detach
    UsbcPresenceTracker t;
    CHECK(t.step(false, false, 0) == P::kUnknown && t.deadline(0) == 0);
    CHECK(t.step(true, true, 10) == P::kPartner);
    CHECK(t.step(true, true, 5000) == P::kPartner && t.deadline(5000) == 0);   // a refresh changes nothing
  }
  {   // a partner gone: counted once the empty port stood kConfirmMs, on every pass
    UsbcPresenceTracker t;
    t.step(true, true, 0);
    CHECK(t.step(true, false, 100) == P::kPartner && t.confirming() && t.deadline(100) == 100 + C);
    CHECK(t.step(true, false, 100 + C - 1) == P::kPartner);
    CHECK(t.step(true, false, 100 + C) == (1u << 2 | P::kEmpty) && !t.confirming());
    CHECK(t.deadline(700) == 700 + UsbcPresenceTracker::kRefreshMs);   // an empty port is refreshed
    for (uint64_t now = 700; now < 60000; now += 333) CHECK(t.step(true, false, now) == (1u << 2 | P::kEmpty));   // once
    CHECK(t.step(true, true, 60000) == (1u << 2 | P::kPartner));
    t.step(true, false, 61000);
    CHECK(t.step(true, false, 61000 + C) == (2u << 2 | P::kEmpty));
  }
  {   // bouncing: an empty read that does not stand counts nothing, however often it comes
    UsbcPresenceTracker t;
    t.step(true, true, 0);
    uint64_t now = 0;
    for (unsigned i = 0; i < 200; ++i) {
      CHECK(P::detaches(t.step(true, false, now += C / 3)) == 0);
      CHECK(P::detaches(t.step(true, false, now += C / 3)) == 0);
      CHECK(t.step(true, true, now += 10) == P::kPartner);
    }
    for (unsigned i = 0; i < 200; ++i) {   // a held indication (not committed) in between restarts the confirmation
      CHECK(P::detaches(t.step(true, false, now += C - 1)) == 0);
      CHECK(t.step(false, false, now += 1) == P::kUnknown);
    }
    CHECK(P::detaches(t.word()) == 0);
  }
  {   // after not knowing: an empty port is a detach (a partner may have come and gone while UCSI was away)
    UsbcPresenceTracker t;
    t.step(true, true, 0);
    t.step(false, false, 10);
    t.step(true, false, 20);
    CHECK(t.step(true, false, 20 + C) == (1u << 2 | P::kEmpty));
    CHECK(t.step(false, false, 30 + C) == (1u << 2 | P::kUnknown));   // the count is kept through unknown
  }
}

// The follower's safety over random sequences: whatever the word, the link and the writability do.
static void testFollowerProperties()
{
  std::mt19937 rng(20261212);
  for (unsigned run = 0; run < 2000; ++run) {
    UsbcFollow f;
    bool overrideOn = true;                // the takeover set it
    uint32_t count = rng() % 4, lastCleared = ~0u;
    bool everCounted = false;
    uint32_t baseline = 0;
    for (unsigned pass = 0; pass < 200; ++pass) {
      if (rng() % 7 == 0) ++count;
      const uint32_t state = rng() % 3;
      const bool current = rng() % 5 != 0;
      const bool live = rng() % 3 == 0, writable = rng() % 4 != 0;
      const uint32_t word = count << 2 | state;
      if (current && !everCounted) {
        everCounted = true;
        baseline = count;
      }
      bool budgets = false;
      const FollowDo d = f.step(current, word, live, writable, &budgets);
      if (d == FollowDo::clear) {
        CHECK(current && state == P::kEmpty && !live && writable && count != baseline);
        CHECK(lastCleared != count);   // at most one clear per detach
        lastCleared = count;
      }
      if (d == FollowDo::set) CHECK(writable && !(current && state == P::kEmpty) && !overrideOn);
      if (budgets) CHECK(current && count != baseline);
      if (d != FollowDo::none) {
        overrideOn = d == FollowDo::set;
        f.done(d, word, true, &budgets);
      }
      CHECK(f.cleared == !overrideOn);
      // the override is never left off while the port is in use or not known and the follower may write
      if (writable && !(current && state == P::kEmpty)) CHECK(overrideOn);
      if (rng() % 50 == 0) {   // a takeover
        f.takenOver();
        overrideOn = true;
      }
    }
  }
}

int main()
{
  testWord();
  testTracker();
  testFollowerProperties();
  std::printf("usbc_presence_host: the word and its publication, the tracker (confirmation, bounce, held, after unknown), the "
              "follower's safety over random sequences: %u checks, %d failure(s)\n", checks, failures);
  return failures ? 1 : 0;
}
