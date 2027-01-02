// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027, Leo Zhang. All rights reserved.
// What the charger offered since it was plugged in (W-644): a charger may send another list of voltages and currents at any time, mostly
// a lower one, and the charge then follows it. Each such change is one log line, written once it is known what the pump made of it, and
// the last few stay in machdep.piano_power_charge. No name or number of the charger itself is in here.
#ifndef PIANO_CHARGE_OFFER_H
#define PIANO_CHARGE_OFFER_H

#include <stdint.h>
#include <string.h>
#ifdef KERNEL
#include <libkern/libkern.h>   // snprintf
#else
#include <stdio.h>
#endif

namespace pianopower {

struct OfferList {
  static constexpr unsigned kObjects = 7;
  uint32_t pdo[kObjects][3] = {};   // lowest mV, highest mV, mA
  uint32_t n = 0;

  void set(const uint32_t (*from)[3], uint32_t count)
  {
    n = count < kObjects ? count : kObjects;
    memset(pdo, 0, sizeof pdo);
    memcpy(pdo, from, n * sizeof pdo[0]);
  }
  bool same(const OfferList &o) const {return n == o.n && !memcmp(pdo, o.pdo, sizeof pdo);}
  // The most power any object of the list gives.
  uint32_t mw() const
  {
    uint32_t most = 0;
    for (unsigned i = 0; i < n; ++i) {
      const uint32_t w = uint32_t(uint64_t(pdo[i][1]) * pdo[i][2] / 1000);
      if (w > most) most = w;
    }
    return most;
  }
  // "3.6-10V/4.95A/49.5W,5V/3A/15W"
  void text(char *buf, size_t cap) const
  {
    size_t used = 0;
    const auto put = [&](const char *fmt, auto... a) {
      if (used + 1 >= cap) return;
      const int w = snprintf(buf + used, cap - used, fmt, a...);
      if (w > 0) used += size_t(w) < cap - used ? size_t(w) : cap - used - 1;
    };
    // thousandths as a decimal number, at most DIGITS (1 or 2) behind the point and no zeroes at the end
    const auto number = [&](uint32_t milli, unsigned digits) {
      uint32_t part = milli % 1000;
      for (unsigned i = digits; i < 3; ++i) part /= 10;
      while (digits && part % 10 == 0) {part /= 10; --digits;}
      put("%u", milli / 1000);
      if (digits) put("%s", ".");
      for (unsigned at = digits == 2 ? 10 : 1; digits; --digits, at /= 10) put("%u", part / at % 10);
    };
    if (cap) buf[0] = 0;
    if (!n) put("%s", "-");
    for (unsigned i = 0; i < n; ++i) {
      if (i) put("%s", ",");
      if (pdo[i][0] != pdo[i][1]) {number(pdo[i][0], 2); put("%s", "-");}
      number(pdo[i][1], 2); put("%s", "V/");
      number(pdo[i][2], 2); put("%s", "A/");
      number(uint32_t(uint64_t(pdo[i][1]) * pdo[i][2] / 1000), 1); put("%s", "W");
    }
  }
};

// What the pump does in this pass.
struct OfferPump {
  bool running = false;             // it carries current
  const uint16_t *exits = nullptr;  // how many sessions ended since the start, by reason: no pass has to see the pump between two sessions
  const char *(*exitName)(int) = nullptr;
  const char *gate = "none";        // what keeps it from starting
  uint32_t askMv = 0, askMa = 0;    // its request
};

struct ChargeOffers {
  static constexpr unsigned kKept = 4;
  static constexpr uint64_t kAnswerMs = 15000;   // a pump that lost the source was back after 8.1 s at most on the bench (charging-policy.md 35)
  static constexpr uint64_t kWentOnMs = 3000;    // a pump that the change stops has stopped long before
  static constexpr uint64_t kRanMs = 3000;       // it ran "before the change": the pump may stop one pass before the list is read

  enum Answer : uint8_t {Waiting, WentOn, Back, Gone, Started, Off, Another, Unplugged};
  struct Change {
    uint64_t atMs = 0, plugMs = 0;     // when, and how long after the plug
    OfferList before, now;
    int32_t inMw = 0;                  // the mean input power before it
    Answer answer = Waiting;
    bool ran = false;
    uint32_t answerMs = 0, askMv = 0, askMa = 0;
    const char *why = "none";
  };

  uint64_t attach = 0;                 // the attachment these lists belong to; 0: nothing attached
  OfferList current, best;             // best: the one with the most power since the plug
  Change kept[kKept];
  unsigned count = 0;                  // changes since the start
  static constexpr unsigned kReasons = 31;   // PIANO_CPS_EXIT_REASONS (PianoPower.cpp asserts it)
  uint64_t ranMs = 0;
  uint16_t ranExits[kReasons] = {}, openExits[kReasons] = {};   // the counts when the pump last ran, and when it did before the open change
  bool ranSeen = false;

  const Change *last(unsigned back) const {return back < count && back < kKept ? &kept[(count - 1 - back) % kKept] : nullptr;}
  bool known() const {return attach && current.n;}
  // The reason of a session that ended since the open change; 0: none did.
  int endedBy(const OfferPump &pump) const
  {
    for (unsigned i = 1; pump.exits && i < kReasons; ++i)
      if (pump.exits[i] != openExits[i]) return int(i);
    return 0;
  }

  // One pass. ATTACHED: when the present attachment began, 0 without one. PDO/N: its list if this pass has one. INMW: the mean input
  // power. DONE(change) for a change whose answer is now known.
  template<class Done>
  void step(uint64_t now, uint64_t attached, const uint32_t (*pdo)[3], uint32_t n, int32_t inMw, const OfferPump &pump, Done done)
  {
    Change *open = count && kept[(count - 1) % kKept].answer == Waiting ? &kept[(count - 1) % kKept] : nullptr;
    const auto close = [&](Answer a) {
      open->answer = a;
      open->answerMs = uint32_t(now - open->atMs);
      open->askMv = pump.askMv; open->askMa = pump.askMa;
      if (a == Off) open->why = pump.gate;
      done(*open);
      open = nullptr;
    };
    if (attached != attach) {
      if (open) close(Unplugged);
      attach = attached;
      current = best = OfferList{};
      ranSeen = false;
    }
    if (open) {
      const uint64_t since = now - open->atMs;
      const int ended = endedBy(pump);
      if (open->ran && ended) open->why = pump.exitName(ended);
      if (pump.running) {
        if (!open->ran) close(Started);
        else if (ended) close(Back);
        else if (since >= kWentOnMs) close(WentOn);
      } else if (since >= kAnswerMs) close(open->ran ? Gone : Off);
    }
    if (attach && n) {
      OfferList list;
      list.set(pdo, n);
      if (!current.n) current = best = list;
      else if (!list.same(current)) {
        const Change *const first = open && open->ran ? open : nullptr;   // it has the pump's state before both
        if (open) close(Another);
        Change &c = kept[count++ % kKept];
        c = Change{};
        c.atMs = now; c.plugMs = now - attach;
        c.before = current; c.now = list;
        c.inMw = inMw;
        c.ran = pump.running || (ranSeen && now - ranMs <= kRanMs);
        if (first) c.ran = true;
        else if (ranSeen) memcpy(openExits, ranExits, sizeof openExits);
        else if (pump.exits) memcpy(openExits, pump.exits, sizeof openExits);
        current = list;
        if (list.mw() > best.mw()) best = list;
      }
    }
    if (pump.running) {
      ranMs = now;
      ranSeen = true;
      if (pump.exits) memcpy(ranExits, pump.exits, sizeof ranExits);
    }
  }

  // The one line of a change, for the log and for machdep.piano_power_charge.
  static void text(const Change &c, char *buf, size_t cap)
  {
    char before[7 * 24] = "", now[7 * 24] = "", pump[96] = "";
    c.before.text(before, sizeof before);
    c.now.text(now, sizeof now);
    const unsigned s = c.answerMs / 1000, tenth = c.answerMs % 1000 / 100;
    switch (c.answer) {
      case Waiting: snprintf(pump, sizeof pump, "%s", "waiting for its answer"); break;
      case WentOn: snprintf(pump, sizeof pump, "went on, asks %umV/%umA", c.askMv, c.askMa); break;
      case Back: snprintf(pump, sizeof pump, "ended (%s), back after %u.%us, asks %umV/%umA", c.why, s, tenth, c.askMv, c.askMa); break;
      case Gone: snprintf(pump, sizeof pump, "ended (%s), not back in %us", c.why, s); break;
      case Started: snprintf(pump, sizeof pump, "started after %u.%us, asks %umV/%umA", s, tenth, c.askMv, c.askMa); break;
      case Off: snprintf(pump, sizeof pump, "stays off (%s)", c.why); break;
      case Another: snprintf(pump, sizeof pump, "another offer after %u.%us", s, tenth); break;
      case Unplugged: snprintf(pump, sizeof pump, "unplugged after %u.%us", s, tenth); break;
    }
    snprintf(buf, cap, "%llus after the plug %s -> %s in_before=%dmW pump: %s", (unsigned long long)(c.plugMs / 1000), before, now,
             c.inMw, pump);
  }
};

}  // namespace pianopower
#endif
