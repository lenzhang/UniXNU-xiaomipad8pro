// SPDX-License-Identifier: GPL-2.0-or-later
// The watch over the thermal thread (docs/drivers/thermal.md section 18): how long it may be silent, the word that says when its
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

// The limits, from the top of a pass (or from the event that brought the load or the trip) to the end of the next one.
//   load  the die rises 299 C/s at most (eight loops, cold: thload/samples.txt lines 11-12); the thread's own cadence is the 100 ms
//         guard, 112.5 ms with the timer's leeway. 150 ms and the 20 ms a cut needs are 51 C: a die at 47 C reaches 98 C.
//   hot   over 85 C (the threshold interrupt starts it): 30 C to the cut at 299 C/s are 100 ms; less the 20 ms. From the 95 C trip,
//         where the ladder holds the die, 20 C at 62 C/s are 320 ms. The cadence is the 50 ms warm guard, 56 ms with the leeway.
//   rest  no core, no GPU at work: the rest sweep's 1 s, 1.125 s with the leeway; no clock to cut, a wake-up and the record only.
constexpr uint32_t kLimitMs[kPaces] = {0, 2000, 150, 75};
// The looks while the stall lasts; while a mailbox request is in flight; when a cluster could not be written. kClaimMs: one core at a
// time takes a look.
constexpr uint32_t kAgainMs = 75, kFlightMs = 10, kSoonMs = 1, kClaimMs = 5;

// The fastest level of each cluster that holds the die without control: 78 % and 73 % of the firmware's cost of the all-core clocks
// that held 95 C on the hottest recorded board (2078 / 2092 MHz, board 46.5 C): about 84 C.
constexpr uint32_t kSafeKhz[2] = {1785600, 1689600};

constexpr const char *paceName(Pace p) { return p == Pace::hot ? "hot" : p == Pace::load ? "load" : p == Pace::rest ? "rest" : "-"; }

// Where the thread is in its pass: one name for each block of registers and each call into something that another thread or driver
// can hold up. No stack can be taken on these kernels, so this is what names the place. The list is in docs section 18.
enum class Stage : uint8_t {
  wait, park, dark, rebase, load, sweep, thresholds, policy, clients, gpu, inputs, battery, charger, skin, knobs, pause, plan, request,
  mailbox, readback, limits, resume, bus, windows, work, clocks, status, console, report, settle
};
constexpr const char *kStageNames[] = {
  "wait", "park", "dark", "rebase", "load", "sweep", "thresholds", "policy", "clients", "gpu", "inputs", "battery", "charger", "skin", "knobs",
  "pause", "plan", "request", "mailbox", "readback", "limits", "resume", "bus", "windows", "work", "clocks", "status", "console", "report",
  "settle"
};
constexpr unsigned kStages = sizeof kStageNames / sizeof kStageNames[0];
static_assert(kStages == unsigned(Stage::settle) + 1);
constexpr const char *stageName(Stage s) { return unsigned(s) < kStages ? kStageNames[unsigned(s)] : "?"; }

// A stage and which of its parts (the TSENS controller, the CPU domain), as one word: the part + 1 in the high byte, 0 none.
constexpr uint16_t place(Stage s, int part = -1) { return uint16_t(unsigned(s) | unsigned(part + 1) << 8); }
constexpr Stage stageOf(uint16_t place) { return Stage(place & 0xff); }
constexpr int partOf(uint16_t place) { return int(place >> 8) - 1; }
struct PlaceText {
  char s[16];
  explicit PlaceText(uint16_t at)
  {
    unsigned n = 0;
    for (const char *p = stageName(stageOf(at)); *p && n < sizeof s - 3; ++p) s[n++] = *p;
    if (partOf(at) >= 0 && partOf(at) < 10) {
      s[n++] = '.';
      s[n++] = char('0' + partOf(at));
    }
    s[n] = 0;
  }
};

// The stages in which the thread itself uses the TSENS registers. What makes it stand is not known yet; one candidate is a register
// access that does not return. Then a second core must not follow it there: the watch takes the clusters without a reading.
constexpr bool sensorsFree(Stage s) { return s != Stage::sweep && s != Stage::thresholds && s != Stage::windows; }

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

// When the next pass is due, for whom, and what the watch has done about it: one word, so that no two of them can disagree.
//   the thread       begin() at the top of a pass, before it reads anything; settle() at its end
//   an event         pull(): work or heat has begun. It only ever raises the pace and brings the time forward, also when the time is
//                    over already; and what came after begin(), which this pass may have missed, outlives its settle()
//   the watch        mark(): what it does belongs to the pass it saw late. A callback that comes too late for that pass does nothing.
// Bits 0-1 the pace, 2-3 the pace asked for since begin(), 4 the clocks taken, 5 seen late, 8-15 the pass's number, 16-63 the time in
// 256 clock units (13 us on the tablets). 0: nothing to watch (before the first pass has ended, parked).
class Watch {
 public:
  enum Mark : uint64_t { kHeld = 1u << 4, kSeen = 1u << 5 };
  enum class Marked { gone, first, again };
  struct Due {
    uint64_t at = 0, since = 0;   // the limit's end; the end of the pass before (settle's result only)
    Pace pace = Pace::none;
    uint8_t pass = 0;
    bool held = false, seen = false;
  };

  // ms: clock units per millisecond.
  void configure(uint64_t ms) { ms_ = ms; }
  uint64_t ticks(uint32_t ms) const { return ms_ * ms; }
  uint64_t limit(Pace p) const { return ms_ * kLimitMs[unsigned(p)]; }

  void begin(uint64_t now)
  {
    begun_ = now;
    __atomic_fetch_and(&due_, ~kAsked, __ATOMIC_ACQ_REL);
  }
  // The pass has ended (Pace::none: the thread parks). Returns what it was due by. The next one is due a limit after this one began:
  // its reading of the sensors is that old, and a pass that waits for an answer of the firmware takes a while. After a pass as long as
  // that the next one follows at once and has a quarter of the limit.
  Due settle(uint64_t now, Pace pace)
  {
    ++pass_;
    uint64_t old = __atomic_load_n(&due_, __ATOMIC_ACQUIRE), next;
    do {
      const unsigned asked = unsigned(old >> 2 & 3), p = asked > unsigned(pace) ? asked : unsigned(pace);
      next = pace == Pace::none ? 0 : time(due(now, limit(Pace(p)))) | uint64_t(pass_) << 8 | asked << 2 | p;
    } while (!__atomic_compare_exchange_n(&due_, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    __atomic_store_n(&look_, 0ull, __ATOMIC_RELEASE);
    Due was = split(old);
    was.since = end_;
    __atomic_store_n(&end_, now, __ATOMIC_RELEASE);
    return was;
  }
  // Any context; the caller wakes the thread after it.
  void pull(uint64_t now, Pace pace)
  {
    const uint64_t at = time(now + limit(pace));
    uint64_t old = __atomic_load_n(&due_, __ATOMIC_ACQUIRE), next;
    do {
      if (!old) return;
      const unsigned p = unsigned(pace), have = unsigned(old & 3), asked = unsigned(old >> 2 & 3);
      const uint64_t was = old & ~0xffffull;
      next = (at < was ? at : was) | (old & 0xfff0) | (asked > p ? asked : p) << 2 | (have > p ? have : p);
    } while (next != old && !__atomic_compare_exchange_n(&due_, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
  }

  // In every callback: one comparison unless the pass is late.
  bool late(uint64_t stamp) const
  {
    const uint64_t due = __atomic_load_n(&due_, __ATOMIC_RELAXED);
    return __builtin_expect(due && stamp > (due & ~0xffffull) >> 8, 0);
  }
  Due due() const { return split(__atomic_load_n(&due_, __ATOMIC_ACQUIRE)); }
  uint64_t passEnd() const { return __atomic_load_n(&end_, __ATOMIC_ACQUIRE); }
  Marked mark(const Due &seen, Mark bit)
  {
    uint64_t old = __atomic_load_n(&due_, __ATOMIC_ACQUIRE);
    do {
      if (!old || uint8_t(old >> 8) != seen.pass) return Marked::gone;
      if (old & bit) return Marked::again;
    } while (!__atomic_compare_exchange_n(&due_, &old, old | bit, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return Marked::first;
  }

  // Late: true for one caller per look.
  bool claim(uint64_t stamp)
  {
    uint64_t look = __atomic_load_n(&look_, __ATOMIC_ACQUIRE);
    if (look && stamp < look) return false;
    if (!__atomic_compare_exchange_n(&look_, &look, stamp + ms_ * kClaimMs, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return false;
    return late(stamp);   // the pass may have ended meanwhile
  }
  // The next look at the pass `seen`. A look that ends after that pass must not put off the first one at the next (settle clears it).
  void lookAgain(const Due &seen, uint64_t stamp, uint32_t ms)
  {
    __atomic_exchange_n(&look_, stamp + ms_ * ms, __ATOMIC_ACQ_REL);
    if (uint8_t(__atomic_load_n(&due_, __ATOMIC_ACQUIRE) >> 8) != seen.pass) __atomic_store_n(&look_, 0ull, __ATOMIC_RELEASE);
  }

  // The watch holds cluster d. Changed only under that cluster's lock, together with its hold.
  void hold(unsigned d, bool on)
  {
    if (on) __atomic_fetch_or(&holding_, 1u << d, __ATOMIC_ACQ_REL);
    else __atomic_fetch_and(&holding_, ~(1u << d), __ATOMIC_ACQ_REL);
  }
  bool holding() const { return __atomic_load_n(&holding_, __ATOMIC_ACQUIRE) != 0; }

 private:
  uint64_t due(uint64_t now, uint64_t limit) const
  {
    const uint64_t least = now + limit / 4, at = (begun_ && begun_ < now ? begun_ : now) + limit;
    return at > least ? at : least;
  }
  static constexpr uint64_t kAsked = 3u << 2;
  static uint64_t time(uint64_t at) { return (at + 255) >> 8 << 16; }
  static Due split(uint64_t w)
  {
    return {(w & ~0xffffull) >> 8, 0, Pace(w & 3), uint8_t(w >> 8), (w & kHeld) != 0, (w & kSeen) != 0};
  }
  uint64_t due_ = 0, look_ = 0, end_ = 0, ms_ = 0;
  uint32_t holding_ = 0;
  uint64_t begun_ = 0; // the thread's, as the next
  uint8_t pass_ = 0;
};

// The place a pass spent its longest time at. The thread's; another context only reads now() and since().
class Stages {
 public:
  void mark(uint16_t next, uint64_t stamp)
  {
    end(stamp);
    __atomic_store_n(&now_, next, __ATOMIC_RELAXED);
  }
  void mark(Stage next, uint64_t stamp) { mark(place(next), stamp); }
  // A stage that may use time up to `from` (the wait's own length).
  void from(uint64_t stamp) { __atomic_store_n(&at_, stamp, __ATOMIC_RELAXED); }
  void end(uint64_t stamp)
  {
    if (stamp > at_ && stamp - at_ > most_) {
      most_ = stamp - at_;
      longest_ = now_;
    }
    __atomic_store_n(&at_, stamp, __ATOMIC_RELAXED);
  }
  uint16_t longest() const { return longest_; }
  uint64_t since() const { return __atomic_load_n(&at_, __ATOMIC_RELAXED); }   // about when it began
  uint16_t now() const { return __atomic_load_n(&now_, __ATOMIC_RELAXED); }
  void restart()
  {
    most_ = 0;
    longest_ = place(Stage::wait);
  }

 private:
  uint64_t at_ = 0, most_ = 0;
  uint16_t now_ = 0, longest_ = 0;
};

// Whether the core the pass stands on still takes a signal. A look sends one and the next look compares that core's count of signals
// taken: nobody waits. Once it took none, that stays the answer for this late pass on this core: the thread may be back before the
// pass ends, and its core with it. One looker at a time; any context reads.
enum class Answer : uint8_t { none, yes, no };
constexpr const char *answerName(Answer a) { return a == Answer::yes ? "yes" : a == Answer::no ? "NO" : "-"; }
class Probe {
 public:
  void restart()
  {
    asked_ = false;
    set(-1, Answer::none);
  }
  // core: where the thread is on a core, -1 nowhere (it waits, or is ready and not dispatched). taken: that core's count. here: the
  // looking core itself, which is an answer. True: send it a signal now.
  bool look(uint64_t stamp, int core, uint32_t taken, bool here, uint64_t patience)
  {
    if (core != this->core()) {
      asked_ = false;
      set(core, Answer::none);
    }
    if (core < 0) return false;
    if (here) {
      if (answer() != Answer::no) set(core, Answer::yes);
      return asked_ = false;
    }
    if (asked_) {
      if (taken == count_ && stamp < sentAt_ + patience) return false;
      set(core, taken != count_ && answer() != Answer::no ? Answer::yes : Answer::no);
    }
    count_ = taken;
    sentAt_ = stamp;
    return asked_ = true;
  }
  int core() const { return int(__atomic_load_n(&seen_, __ATOMIC_ACQUIRE) >> 8) - 1; }
  Answer answer() const { return Answer(__atomic_load_n(&seen_, __ATOMIC_ACQUIRE) & 0xff); }

 private:
  void set(int core, Answer a) { __atomic_store_n(&seen_, unsigned(core + 1) << 8 | unsigned(a), __ATOMIC_RELEASE); }
  uint64_t sentAt_ = 0;
  uint32_t seen_ = 0, count_ = 0;
  bool asked_ = false;
};
constexpr uint32_t kAnswerMs = 5;

// The interrupts taken since the watch saw that a pass is late. A device whose interrupt comes again and again holds up whatever runs
// on the core that takes it, at any place, and the thread is charged for the time.
struct Irqs {
  uint32_t ms = 0;        // counted over so long, 0: not counted
  uint32_t top = 0, count = 0, others = 0;   // the GIC's number of the most frequent device interrupt; how often; all other devices'
  uint32_t timer = 0, signals = 0;           // the core's own (the thread's core, else the boot core, which takes the devices')
};
// The first count is the thread call's, the second that of whoever reports. No lock: a new first count begins with the next late pass
// only, and a reader that meets one says "not counted".
class IrqCount {
 public:
  static constexpr uint32_t kFirst = 32, kEnd = 1020, kCores = 8;
  // read(id): devices by number; timer and signals: the counts of the cores.
  template <class Read> void begin(uint32_t event, uint64_t now, Read read, const volatile uint32_t *timer, const volatile uint32_t *signals)
  {
    __atomic_store_n(&event_, 0u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    for (uint32_t id = kFirst; id < kEnd; ++id) __atomic_store_n(&base_[id - kFirst], uint32_t(read(id)), __ATOMIC_RELAXED);
    for (uint32_t c = 0; c < kCores; ++c) {
      __atomic_store_n(&timer_[c], timer[c], __ATOMIC_RELAXED);
      __atomic_store_n(&signals_[c], signals[c], __ATOMIC_RELAXED);
    }
    __atomic_store_n(&at_, now, __ATOMIC_RELAXED);
    __atomic_store_n(&event_, event, __ATOMIC_RELEASE);
  }
  // msTicks: clock ticks in a ms.
  template <class Read> Irqs since(uint32_t event, uint64_t now, uint64_t msTicks, int core, Read read, const volatile uint32_t *timer,
                                   const volatile uint32_t *signals) const
  {
    Irqs n;
    if (!event || !msTicks || __atomic_load_n(&event_, __ATOMIC_ACQUIRE) != event) return n;
    uint64_t all = 0;
    for (uint32_t id = kFirst; id < kEnd; ++id) {
      const uint32_t more = uint32_t(read(id)) - __atomic_load_n(&base_[id - kFirst], __ATOMIC_RELAXED);
      all += more;
      if (more > n.count) n.count = more, n.top = id;
    }
    const uint32_t c = core < 0 ? 0 : uint32_t(core) % kCores;
    n.others = uint32_t(all - n.count);
    n.timer = timer[c] - __atomic_load_n(&timer_[c], __ATOMIC_RELAXED);
    n.signals = signals[c] - __atomic_load_n(&signals_[c], __ATOMIC_RELAXED);
    const uint64_t at = __atomic_load_n(&at_, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&event_, __ATOMIC_RELAXED) != event) return {};
    n.ms = now > at ? uint32_t((now - at) / msTicks) : 0;
    if (!n.ms) n.ms = 1;
    return n;
  }

 private:
  uint64_t at_ = 0;
  uint32_t event_ = 0, base_[kEnd - kFirst] = {}, timer_[kCores] = {}, signals_[kCores] = {};
};

// One pass that ended over its limit.
struct Gap {
  uint64_t upMs = 0;      // uptime at its end
  uint32_t ms = 0, lateMs = 0, ownUs = 0;   // from the end of the pass before to its own; past the limit; the thread's CPU time in it
  Pace pace = Pace::none;
  uint16_t stage = 0;     // the place of its longest time
  uint8_t from = 0, to = 0;   // the core at its start and at its end
  bool acted = false;     // the watch took the clock
  int8_t core = -2;       // the watch's last look: the core it stood on, -1 none, -2 the watch did not look
  Answer answer = Answer::none;
  Irqs irqs;
};

// Written by the thread alone, copied by the sysctl's reader without a lock (a reader never makes the thread wait).
class Record {
 public:
  static constexpr unsigned kKept = 8;
  struct Copy {
    uint32_t longestLoadMs = 0, longestRestMs = 0, over = 0, kept = 0;
    Gap gaps[kKept];      // the newest first
  };

  // Every pass. rest: its whole length when the pass before it ended at rest; load: how long it was owed under load or heat, which
  // is less when that began in the middle.
  void pass(uint32_t restMs, uint32_t loadMs)
  {
    if (restMs > all_.longestRestMs) __atomic_store_n(&all_.longestRestMs, restMs, __ATOMIC_RELAXED);
    if (loadMs > all_.longestLoadMs) __atomic_store_n(&all_.longestLoadMs, loadMs, __ATOMIC_RELAXED);
  }
  // Every one of the first 20 and then each 100th is worth a console line: true.
  static constexpr bool shown(uint32_t n) { return n <= 20 || n % 100 == 0; }
  bool add(const Gap &g)
  {
    __atomic_store_n(&version_, version_ + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    for (unsigned i = kKept - 1; i; --i) all_.gaps[i] = all_.gaps[i - 1];
    all_.gaps[0] = g;
    if (all_.kept < kKept) ++all_.kept;
    ++all_.over;
    __atomic_store_n(&version_, version_ + 1, __ATOMIC_RELEASE);
    return shown(all_.over);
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
  uint32_t version_ = 0;
};

}  // namespace pianothermal::stall

namespace pianothermal {
extern stall::Watch gStall;   // PianoThermal.cpp; the uplow handler pulls it (PianoThermalIrq.cpp)
}
#endif
