// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of UsbcPresence.h: the USB-C presence word PianoUsbHost publishes (a detach is counted once per empty port, a repeated
// status changes nothing, not knowing keeps the count), its reader's wake-up at each change and at no other time, the override words,
// and the device-side follower's safety properties: never a clear without a published word that reads empty now, never while a host
// drives the bus, never while not writable, at most one clear per detach, the override set again as soon as the port is in use or not
// known. The gadget-level scenarios (the NCM link live, the re-arm, the budgets) are in usb_gadget_host.cpp.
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
  const SessionWords on = sessionWords(0x00010000u, 0x00000100u, true);
  CHECK(on.hs == (0x00010000u | 1u << 20 | 1u << 28) && on.ss == (0x00000100u | 1u << 24) && sessionOverrideOn(on.hs, on.ss));
  const SessionWords off = sessionWords(on.hs, on.ss, false);
  CHECK(off.hs == 0x00010000u && off.ss == 0x00000100u && !sessionOverrideOn(off.hs, off.ss));
  CHECK(!sessionOverrideOn(on.hs, off.ss) && !sessionOverrideOn(off.hs, on.ss));
}

static void testNext()
{
  uint32_t w = 0;
  const auto step = [&w](bool known, bool connected) { return w = P::next(w, known, connected); };
  CHECK(step(false, false) == P::kUnknown);
  CHECK(step(true, true) == P::kPartner);
  CHECK(step(true, true) == P::kPartner);
  CHECK(step(true, false) == (1u << 2 | P::kEmpty));   // counted at the first committed empty status
  CHECK(step(true, false) == (1u << 2 | P::kEmpty));   // once
  CHECK(step(true, true) == (1u << 2 | P::kPartner));
  CHECK(step(false, false) == (1u << 2 | P::kUnknown));   // the count is kept through not knowing
  CHECK(step(true, true) == (1u << 2 | P::kPartner));     // the same partner is back: no detach
  CHECK(step(false, true) == (1u << 2 | P::kUnknown));
  CHECK(step(true, false) == (2u << 2 | P::kEmpty));   // a partner may have come and gone meanwhile: a detach
}

// The reader that sleeps on its own word: moved and woken after each change, and only then.
static void testWaiter()
{
  UsbcPort port{};
  volatile uint32_t wake = 7;
  unsigned wakeups = 0;
  uint32_t seenAtWake = ~0u;
  const auto publish = [&](uint32_t next) {
    port.publish(next, [&](volatile uint32_t *w) {
      CHECK(w == &wake);
      seenAtWake = port.read();   // the new word is there before the wake-up
      ++wakeups;
    });
  };
  publish(P::kPartner);   // nobody follows yet
  CHECK(port.read() == P::kPartner && wakeups == 0 && wake == 7);
  port.follow(&wake);
  publish(P::kPartner);   // a repeated status wakes nobody: no periodic refresh
  CHECK(wakeups == 0 && wake == 7);
  publish(1u << 2 | P::kEmpty);
  CHECK(wakeups == 1 && wake == 8 && seenAtWake == (1u << 2 | P::kEmpty));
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
  testNext();
  testWaiter();
  testFollowerProperties();
  std::printf("usbc_presence_host: the word, one count per detach, the reader's wake-ups, the "
              "follower's safety over random sequences: %u checks, %d failure(s)\n", checks, failures);
  return failures ? 1 : 0;
}
