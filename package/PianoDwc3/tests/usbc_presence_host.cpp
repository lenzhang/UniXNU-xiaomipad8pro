// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of UsbcPresence.h: the USB-C presence word PianoUsbHost publishes (a detach is counted once per empty port, a repeated
// status changes nothing, not knowing keeps the count, a UFP is a peripheral), its reader's wake-up at each change and at no other time,
// the override words, and the device-side follower's properties: off only for a port read empty or with a peripheral, never while a host
// drives the bus, no write while not writable and none that changes nothing, on for a computer or a charger at once, and on again once
// nothing is known for kWaitUs. The gadget-level scenarios (the NCM link live, the re-arm, the budgets) are in usb_gadget_host.cpp, the
// port's in usbc_port_host.cpp.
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
  CHECK(P::state(0) == P::kUnknown && P::detaches(0) == 0);
  for (uint32_t state = 0; state < 4; ++state) CHECK(P::state(7u << 2 | state) == state && P::detaches(7u << 2 | state) == 7);
  for (unsigned type = 0; type < 8; ++type) CHECK(P::peripheral(type) == (type == 2 || type == 4));
  const SessionWords on = sessionWords(0x00010000u, 0x00000100u, true);
  CHECK(on.hs == (0x00010000u | 1u << 20 | 1u << 28) && on.ss == (0x00000100u | 1u << 24) && sessionOverrideOn(on.hs, on.ss));
  const SessionWords off = sessionWords(on.hs, on.ss, false);
  CHECK(off.hs == 0x00010000u && off.ss == 0x00000100u && !sessionOverrideOn(off.hs, off.ss));
  CHECK(!sessionOverrideOn(on.hs, off.ss) && !sessionOverrideOn(off.hs, on.ss));
}

static void testNext()
{
  uint32_t w = 0;
  const auto step = [&w](bool known, bool connected, unsigned type = 1) { return w = P::next(w, known, connected, type); };
  CHECK(step(false, false) == P::kUnknown);
  CHECK(step(true, true) == P::kHost);
  CHECK(step(true, true) == P::kHost);
  CHECK(step(true, false) == (1u << 2 | P::kEmpty));   // counted at the first committed empty status
  CHECK(step(true, false) == (1u << 2 | P::kEmpty));   // once
  CHECK(step(true, true) == (1u << 2 | P::kHost));
  CHECK(step(false, false) == (1u << 2 | P::kUnknown));   // the count is kept through not knowing
  CHECK(step(true, true) == (1u << 2 | P::kHost));     // the same partner is back: no detach
  CHECK(step(false, true) == (1u << 2 | P::kUnknown));
  CHECK(step(true, false) == (2u << 2 | P::kEmpty));   // a partner may have come and gone meanwhile: a detach
  CHECK(step(true, true, 2) == (2u << 2 | P::kPeripheral));
  CHECK(step(true, true, 4) == (2u << 2 | P::kPeripheral));   // behind a powered cable
  CHECK(step(true, true, 1) == (2u << 2 | P::kHost));         // a data-role swap: the same connection
  CHECK(step(true, false, 2) == (3u << 2 | P::kEmpty));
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
  publish(P::kHost);   // nobody follows yet
  CHECK(port.read() == P::kHost && wakeups == 0 && wake == 7);
  port.follow(&wake);
  publish(P::kHost);   // a repeated status wakes nobody: no periodic refresh
  CHECK(wakeups == 0 && wake == 7);
  publish(1u << 2 | P::kEmpty);
  CHECK(wakeups == 1 && wake == 8 && seenAtWake == (1u << 2 | P::kEmpty));
}

// The follower over random sequences: whatever the word, the link, the writability and the clock do.
static void testFollowerProperties()
{
  std::mt19937 rng(20261212);
  for (unsigned run = 0; run < 2000; ++run) {
    UsbcFollow f;
    bool on = f.takeOver(false, 0, 0);
    CHECK(on);   // nothing known at the boot
    uint32_t count = rng() % 4;
    uint64_t now = 1000000, unknownSince = 0;
    for (unsigned pass = 0; pass < 200; ++pass) {
      now += rng() % 4000000;
      if (rng() % 7 == 0) ++count;
      const uint32_t state = rng() % 3 ? P::kUnknown : rng() % 4;
      const bool current = rng() % 5 != 0;
      const bool live = rng() % 3 == 0, writable = rng() % 4 != 0;
      const uint32_t word = count << 2 | state, seen = current ? state : P::kUnknown;
      if (seen != P::kUnknown) unknownSince = 0;
      else if (!unknownSince) unknownSince = now;
      if (rng() % 50 == 0) {   // a takeover: by the port as well
        const bool was = on;
        on = f.takeOver(current, word, now);
        if (seen != P::kUnknown) CHECK(on == (seen == P::kHost));
        else if (was) CHECK(on);
        CHECK(on == f.session());
        continue;
      }
      bool budgets = false;
      const FollowDo d = f.step(current, word, live, writable, now, &budgets);
      if (budgets) CHECK(current && f.counted);
      if (d == FollowDo::clear) CHECK((seen == P::kEmpty || seen == P::kPeripheral) && !live && writable && on);
      if (d == FollowDo::set) CHECK(writable && !on && (seen == P::kHost || (seen == P::kUnknown)));
      if (d != FollowDo::none) {
        on = d == FollowDo::set;
        f.done(d, word, true, &budgets);
      }
      CHECK(f.session() == on);
      if (writable && seen == P::kHost) CHECK(on);
      if (writable && !live && (seen == P::kEmpty || seen == P::kPeripheral)) CHECK(!on);
      if (writable && seen == P::kUnknown && now - unknownSince >= UsbcFollow::kWaitUs) CHECK(on);   // the debug channel without UCSI
      if (!on && seen == P::kUnknown && writable) CHECK(f.dueUs() && f.dueUs() <= unknownSince + UsbcFollow::kWaitUs);   // the clock wakes it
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
              "follower over random sequences: %u checks, %d failure(s)\n", checks, failures);
  return failures ? 1 : 0;
}
