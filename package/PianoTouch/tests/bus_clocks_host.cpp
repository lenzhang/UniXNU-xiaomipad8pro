// SPDX-License-Identifier: BSD-2-Clause-Patent
// The SPI engine's clocks across a system sleep: voteSe2Clocks(), se2Power(), se2Clocked() and park() as PianoTouch.cpp has them
// (run-bus-clocks-host.sh takes them out of it) over a model of GCC's vote word and its branches.
#include <cstdio>
#include <cstdlib>
#include <functional>
#include "../Se2Bus.h"

using namespace pianotouch;
static unsigned checks;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } ++checks; } while (0)

extern "C" {
volatile uint32_t sm8750_gcc_vote_owner;
volatile uint8_t sm8750_gcc_branch_users[32];
}

constexpr uint32_t kBoot = 0x0b3c2580;          // tablet 1's word before this change, asleep and awake
constexpr uint32_t kHubPart = pianogcc::kHub | pianogcc::kHubEngines;
static uint32_t votes, busy, slow, notes, writes;   // busy: the engine's command runs; slow: the branches start after that many reads
static unsigned delays, freeLockAfter;
static struct { uintptr_t va; } gGcc;
static int gSe;
constexpr uint32_t SE_GENI_STATUS = 0x40;

static uint32_t gcc(uint32_t off)
{
  if (off == kGccVote) return votes;
  if ((votes & kVoteBits) != kVoteBits) return kClockOff;
  if (slow) --slow;
  return slow ? kClockOff : 0;
}
static void wr32(uintptr_t at, uint32_t v)
{
  CHECK(at == kGccVote && sm8750_gcc_vote_owner == kGccVoteTag);   // the word is shared: only under its lock
  CHECK(!((votes ^ v) & kHubPart));                                // the I2C hub is PianoAudio's
  votes = v;
  ++writes;
}
static void dsb() {}
static void IODelay(unsigned) { if (freeLockAfter && ++delays == freeLockAfter) sm8750_gcc_vote_owner = 0; }
static uint32_t seRd(int *, uint32_t)
{
  CHECK((votes & kVoteBits) == kVoteBits);      // an engine register with its clock off stops the bus
  return 0;
}
static void note(const char *, ...) { ++notes; }

struct PianoTouch {
  enum class BusKind : uint8_t { none, geni, gpio };
  BusKind fBus = BusKind::geni;
  uint32_t fClockLosses = 0, fClockRests = 0, wakes = 0;
  bool fClocksGiven = false, fParked = false, fSystemOff = false;
  std::function<void()> asleep;
  struct { uint32_t now() { return 0; } } fWake;
  bool stopping() const { return false; }
  bool engineIdle() { return (void)seRd(&gSe, SE_GENI_STATUS), !busy; }
  void waitParked(uint32_t) { asleep(); }
  void se2Power(bool on);
  bool se2Clocked();
  void park();
};
#include PIANO_BUS_CLOCKS

int main()
{
  PianoTouch t;
  votes = kBoot;
  // Bring-up: our bits are there already, and counted all the same; a second vote writes nothing.
  CHECK(voteSe2Clocks().needed && votes == kBoot && gVotesCounted && sm8750_gcc_branch_users[24] == 1);
  CHECK(!voteSe2Clocks().needed && !sm8750_gcc_vote_owner && sm8750_gcc_branch_users[24] == 1);

  // Two sleeps. Asleep nothing of QUP1 is voted, the boot chain's two engines included; awake again ours are, and run.
  for (unsigned night = 0; night < 2; ++night) {
    unsigned waits = 0;
    t.fSystemOff = true;
    t.asleep = [&] {
      CHECK(t.fParked && !(votes & (pianogcc::kQup1 | pianogcc::kQup1Engines)) && votes == (kBoot & kHubPart));
      if (++waits == 3) t.fSystemOff = false;
    };
    slow = 7;
    t.park();
    CHECK(waits == 3 && !t.fParked && !slow && votes == ((kBoot & kHubPart) | kVoteBits) && sm8750_gcc_branch_users[24] == 1);
    CHECK(t.se2Clocked() && !t.fClockLosses && !sm8750_gcc_vote_owner);
  }

  // The system is on again before the thread parks: off and on once, no wait.
  t.asleep = [] { CHECK(false); };
  t.park();
  CHECK((votes & kVoteBits) == kVoteBits);
  // An engine that still works keeps its clocks.
  busy = 1;
  t.fSystemOff = true;
  t.asleep = [&] { CHECK((votes & kVoteBits) == kVoteBits); t.fSystemOff = false; };
  t.park();
  busy = 0;
  CHECK((votes & kVoteBits) == kVoteBits && sm8750_gcc_branch_users[24] == 1);

  // Another driver holds the word: the clocks stay on for that sleep; held at the wake, the next transfer's check takes them.
  sm8750_gcc_vote_owner = 0x41383330;
  t.fSystemOff = true;
  const uint32_t said = notes, before = votes;
  t.park();
  CHECK(votes == before && notes > said && gVotesCounted);
  sm8750_gcc_vote_owner = 0;
  t.fSystemOff = true;
  t.asleep = [&] { sm8750_gcc_vote_owner = 0x41383330; t.fSystemOff = false; };
  t.park();
  CHECK(!(votes & kVoteBits) && !gVotesCounted);
  sm8750_gcc_vote_owner = 0;
  CHECK(!t.se2Clocked() && t.fClockLosses == 1 && t.se2Clocked() && sm8750_gcc_branch_users[24] == 1);
  // A word that answers all ones is not written.
  votes = UINT32_MAX;
  const uint32_t stores = writes;
  CHECK(voteSe2Clocks(false).locked && writes == stores && gVotesCounted);

  // By hand (no engine): no engine register is read, the clocks nobody took are left alone.
  votes = 0;
  gVotesCounted = false;
  PianoTouch wires;
  wires.fBus = PianoTouch::BusKind::gpio;
  wires.park();
  CHECK(!votes && writes == stores);
  printf("bus_clocks: PASS (%u checks: two sleeps, an early wake, a busy engine, a held word, no clock)\n", checks);
}
