// SPDX-License-Identifier: GPL-2.0-or-later
// The watch over the thermal thread (docs/drivers/thermal.md section 13.8): how long it may be silent, the word that says when its
// next pass is late, and the record of the passes that were. One pass of that thread has stood still for 2 to 25 s (since Step 93,
// both tablets); the clusters then keep their last level, and neither the junction ladder, the 115 C cut nor the 125 C halt acts.
// The scheduler's callbacks go on during such a stall, so they compare one word (SchedulerCallbacks.inc); what they do when it is
// late is in StallWatch.inc. Portable: tests/stall_watch_host.cpp and tests/thermal_stall.cpp.
#ifndef PIANO_THERMAL_STALL_WATCH_H
#define PIANO_THERMAL_STALL_WATCH_H
#include <stdint.h>

namespace pianothermal::stall {

// What the thread left behind at the end of a pass: nothing to watch (parked), at rest, a core or the GPU at work, a trip reached.
enum class Pace : uint8_t { none, rest, load, hot };
constexpr unsigned kPaces = 4;

// The limits, from the end of a pass (or from the event that brought the load or the trip) to the end of the next one.
//   load  the die rises 299 C/s at most (eight loops, cold: thload/samples.txt lines 11-12); the thread's own cadence is the 100 ms
//         guard, 112.5 ms with the timer's leeway. 150 ms and the 20 ms a cut needs are 51 C: a die at 47 C reaches 98 C.
//   hot   over 85 C (the threshold interrupt starts it): 30 C to the cut at 299 C/s are 100 ms, 8.5 C from the highest controlled
//         reading (106.5 C) at 62 C/s 137 ms; less the 20 ms. The cadence is the 50 ms warm guard, 56 ms with the leeway.
//   rest  no core, no GPU at work: the rest sweep's 1 s, 1.125 s with the leeway; no clock to cut, a wake-up and the record only.
constexpr uint32_t kLimitMs[kPaces] = {0, 2000, 150, 75};
constexpr uint32_t kAgainMs = 75, kSoonMs = 1;   // the next look while the stall lasts; when a cluster could not be written
// A cold start crosses the 105 C trip at 207 C/s, 8.5 C under what 75 ms and the cut's 20 ms would need. So after kPeekMs without a
// pass in the hot pace the watch reads the sensors itself every kPeekAgainMs, and takes the clusters before the limit once a cpu zone
// is within kNearCutDeci of the cut: 7 C are 20 ms at 299 C/s and leave 1 C, and 108 C is above every controlled reading.
constexpr uint32_t kPeekMs = 25, kPeekAgainMs = 5;
constexpr int32_t kNearCutDeci = 70;

// The fastest level of each cluster that holds the die without control: 78 % and 73 % of the firmware's cost of the all-core clocks
// that held 95 C on the hottest recorded board (2078 / 2092 MHz, board 46.5 C): about 84 C.
constexpr uint32_t kSafeKhz[2] = {1785600, 1689600};

constexpr const char *paceName(Pace p) { return p == Pace::hot ? "hot" : p == Pace::load ? "load" : p == Pace::rest ? "rest" : "-"; }

// Where the thread is in its pass.
enum class Stage : uint8_t { wait, top, sweep, pause, inputs, plan, request, mailbox, readback, resume, after, windows, settle };
constexpr const char *stageName(Stage s)
{
  constexpr const char *const names[] = {"wait", "top", "sweep", "pause", "inputs", "plan", "request", "mailbox", "readback", "resume",
                                         "after", "windows", "settle"};
  return unsigned(s) < sizeof names / sizeof names[0] ? names[unsigned(s)] : "?";
}

// The stages in which the thread itself uses the TSENS registers. What makes it stand is not known yet; one candidate is a register
// access that does not return. Then a second core must not follow it there: the watch takes the clusters without a reading.
constexpr bool sensorsFree(Stage s) { return s != Stage::sweep && s != Stage::windows; }

// One look at a time, and none that waits for a look which itself does not return: that one was in the sensors (the clusters are
// written first), so from then on the watch reads none.
class Look {
 public:
  bool begin(uint64_t stamp, uint64_t patience)
  {
    uint64_t was = __atomic_load_n(&since_, __ATOMIC_ACQUIRE);
    if (was && stamp < was + patience) return false;
    if (!__atomic_compare_exchange_n(&since_, &was, stamp | 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return false;
    if (was) __atomic_store_n(&blind_, 1u, __ATOMIC_RELEASE);
    return true;
  }
  void end() { __atomic_store_n(&since_, 0ull, __ATOMIC_RELEASE); }
  bool blind() const { return __atomic_load_n(&blind_, __ATOMIC_ACQUIRE) != 0; }

 private:
  uint64_t since_ = 0;
  uint32_t blind_ = 0;
};
constexpr uint32_t kLookMs = 10;

// The time from which a callback looks (the limit; in the hot pace kPeekMs), with the pace in its two low bits; 0: nothing to watch.
// The thread puts it at the end of a pass; a load event or a threshold interrupt may bring it forward; a callback that finds it past
// looks. The clock's units are the caller's (configure).
class Watch {
 public:
  struct Due {
    uint64_t from = 0, at = 0;   // the end of the last pass, or the event that brought the limit forward; the limit's end
    Pace pace = Pace::none;
  };

  // ms: clock units per millisecond.
  void configure(uint64_t ms)
  {
    ms_ = ms;
    for (unsigned i = 1; i < kPaces; ++i) {
      limit_[i] = ms * kLimitMs[i];
      look1_[i] = Pace(i) == Pace::hot ? ms * kPeekMs : limit_[i];
    }
  }
  uint64_t ticks(uint32_t ms) const { return ms_ * ms; }

  // The thread: the pass has ended (Pace::none: it parks). What it was due by.
  Due settle(uint64_t now, Pace pace)
  {
    const Due was = split(__atomic_exchange_n(&due_, pace == Pace::none ? 0 : word(now, pace), __ATOMIC_ACQ_REL));
    __atomic_store_n(&look_, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&acted_, 0u, __ATOMIC_RELEASE);
    return was;
  }
  // Any context: work or heat has begun; the pass it asks for is due sooner. Nothing before the first pass or while parked.
  void pull(uint64_t now, Pace pace)
  {
    const uint64_t next = word(now, pace);
    uint64_t old = __atomic_load_n(&due_, __ATOMIC_ACQUIRE);
    while (old && next < old && !__atomic_compare_exchange_n(&due_, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    }
  }

  // In every callback: one comparison unless the pass is late.
  bool late(uint64_t stamp) const
  {
    const uint64_t due = __atomic_load_n(&due_, __ATOMIC_RELAXED);
    return __builtin_expect(due && stamp > due, 0);
  }
  // Late: true for one caller per look.
  bool claim(uint64_t stamp)
  {
    uint64_t look = __atomic_load_n(&look_, __ATOMIC_ACQUIRE);
    if (look && stamp < look) return false;
    if (!__atomic_compare_exchange_n(&look_, &look, stamp + ms_ * kPeekAgainMs, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return false;
    return late(stamp);   // the pass may have ended meanwhile
  }
  void lookAgain(uint64_t stamp, uint32_t ms) { __atomic_store_n(&look_, stamp + ms_ * ms, __ATOMIC_RELEASE); }
  // Once per stall: the watch acts for the first time.
  bool firstAct() { return !__atomic_exchange_n(&acted_, 1u, __ATOMIC_ACQ_REL); }
  Due due() const { return split(__atomic_load_n(&due_, __ATOMIC_ACQUIRE)); }

  // The watch holds a cluster: the thread's next pass reads the sensors and takes the clock back.
  void hold(bool on) { __atomic_store_n(&holding_, on ? 1u : 0u, __ATOMIC_RELEASE); }
  bool holding() const { return __atomic_load_n(&holding_, __ATOMIC_ACQUIRE) != 0; }

 private:
  uint64_t word(uint64_t now, Pace p) const { return ((now + look1_[unsigned(p)]) & ~3ull) | uint64_t(p); }
  Due split(uint64_t w) const
  {
    if (!w) return {};
    const uint64_t from = (w & ~3ull) - look1_[w & 3];
    return {from, from + limit_[w & 3], Pace(w & 3)};
  }
  uint64_t due_ = 0, look_ = 0, limit_[kPaces] = {}, look1_[kPaces] = {}, ms_ = 0;
  uint32_t holding_ = 0, acted_ = 0;
};

// The stage a pass spent its longest time in. The thread's; another context only reads now().
class Stages {
 public:
  void mark(Stage next, uint64_t stamp)
  {
    end(stamp);
    __atomic_store_n(&now_, uint8_t(next), __ATOMIC_RELAXED);
  }
  // A stage that may use time up to `from` (the wait's own length).
  void from(uint64_t stamp) { __atomic_store_n(&at_, stamp, __ATOMIC_RELAXED); }
  void end(uint64_t stamp)
  {
    if (stamp > at_ && stamp - at_ > most_) {
      most_ = stamp - at_;
      longest_ = Stage(now_);
    }
    __atomic_store_n(&at_, stamp, __ATOMIC_RELAXED);
  }
  Stage longest() const { return longest_; }
  uint64_t since() const { return __atomic_load_n(&at_, __ATOMIC_RELAXED); }   // about when it began
  Stage now() const { return Stage(__atomic_load_n(&now_, __ATOMIC_RELAXED)); }
  void restart()
  {
    most_ = 0;
    longest_ = Stage::wait;
  }

 private:
  uint64_t at_ = 0, most_ = 0;
  uint8_t now_ = 0;
  Stage longest_ = Stage::wait;
};

// One pass that ended over its limit, or in which the watch took the clock before it.
struct Gap {
  uint64_t upMs = 0;      // uptime at its end
  uint32_t ms = 0, limitMs = 0, ownUs = 0;   // its length, the limit, the thread's own CPU time in it
  Pace pace = Pace::none;
  Stage stage = Stage::wait;
  uint8_t from = 0, to = 0;   // the core at its start and at its end
  bool acted = false;     // the watch took the clock
};

// Written by the thread alone, copied by the sysctl's reader without a lock (a reader never makes the thread wait).
class Record {
 public:
  static constexpr unsigned kKept = 8;
  struct Copy {
    uint32_t longestLoadMs = 0, longestRestMs = 0, over = 0, kept = 0;
    Gap gaps[kKept];      // the newest first
  };

  void pass(Pace pace, uint32_t ms)
  {
    uint32_t &longest = pace == Pace::rest ? all_.longestRestMs : all_.longestLoadMs;
    if (ms > longest) __atomic_store_n(&longest, ms, __ATOMIC_RELAXED);
  }
  // Every one of the first 20 and then each 100th is worth a console line: true.
  static constexpr bool shown(uint32_t n) { return n <= 20 || n % 100 == 0; }
  bool add(const Gap &g, bool over)
  {
    __atomic_store_n(&version_, version_ + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    for (unsigned i = kKept - 1; i; --i) all_.gaps[i] = all_.gaps[i - 1];
    all_.gaps[0] = g;
    if (all_.kept < kKept) ++all_.kept;
    if (over) ++all_.over;
    ++added_;
    __atomic_store_n(&version_, version_ + 1, __ATOMIC_RELEASE);
    return shown(added_);
  }
  // False: the thread wrote during every try.
  bool copy(Copy &out) const
  {
    for (unsigned tries = 0; tries < 8; ++tries) {
      const uint32_t before = __atomic_load_n(&version_, __ATOMIC_ACQUIRE);
      if (before & 1) continue;
      out = all_;
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      if (__atomic_load_n(&version_, __ATOMIC_RELAXED) == before) return true;
    }
    return false;
  }

 private:
  Copy all_;
  uint32_t version_ = 0, added_ = 0;
};

}  // namespace pianothermal::stall

namespace pianothermal {
extern stall::Watch gStall;   // PianoThermal.cpp; the uplow handler pulls it (PianoThermalIrq.cpp)
}
#endif
