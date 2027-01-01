// SPDX-License-Identifier: BSD-2-Clause-Patent
// The amplifiers' bus across a system sleep: Bus and boardBusPower() as AudioBoard.cpp has them (run-audio-host.sh takes them out of it)
// over a model of GCC's vote word and the hub's branches.
#include "../AudioBoard.h"
#include "../GeniI2c.h"
#include <cstdio>
#include <cstdlib>

using namespace pianoaudio;
static unsigned checks;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } ++checks; } while (0)

extern "C" {
volatile uint32_t sm8750_gcc_vote_owner;
volatile uint8_t sm8750_gcc_branch_users[32];
}
constexpr uint32_t kBoot = 0x0b3c2580, kQup1Part = pianogcc::kQup1 | pianogcc::kQup1Engines;
constexpr uintptr_t kClocksVa = 0x100000, kEngineVa = 0x900000;
static uint32_t votes, engineReads;
static unsigned slow;            // the branches start after that many reads

struct Region { uintptr_t va; };
static uint32_t rd32(uintptr_t at)
{
  if (at == kClocksVa + hub::kVote) return votes;
  if (at >= kEngineVa) {
    CHECK((votes & hub::kClocks) == hub::kClocks);     // an engine register with its clock off stops the bus
    ++engineReads;
    return 0;
  }
  if ((votes & hub::kClocks) != hub::kClocks) return 1u << 31;
  if (slow) --slow;
  return slow ? 1u << 31 : 0;
}
static void wr32(uintptr_t at, uint32_t v)
{
  CHECK(at == kClocksVa + hub::kVote && sm8750_gcc_vote_owner == 0x41554430);
  CHECK(!((votes ^ v) & kQup1Part));                   // QUP1 is PianoTouch's
  votes = v;
}
static void IODelay(unsigned) {}
static uint64_t mach_absolute_time() { return 0; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
static unsigned said;
static void piano_audio_log(const char *, ...) { ++said; }
namespace pianoaudio {
#include PIANO_BUS_POWER
}

int main()
{
  votes = kBoot;
  boardBusPower(false);                                // no bus (no amplifiers asked for): nothing
  CHECK(votes == kBoot && !said);
  gBus.clocks.va = kClocksVa;
  gBus.engine.va = kEngineVa;
  gBus.usable = true;
  CHECK(gBus.vote(hub::kClocks) && gBus.vote(hub::kClocks) && votes == kBoot && sm8750_gcc_branch_users[10] == 1);
  for (unsigned night = 0; night < 2; ++night) {
    boardBusPower(false);
    CHECK(votes == (kBoot & kQup1Part) && !sm8750_gcc_branch_users[10]);        // the backlight engine's leftover clock too
    const uint32_t reads = engineReads;
    uint8_t reg[1] = {};
    CHECK(hub::transfer(gBus, 0x34, reg, 1, nullptr, 0).rc && engineReads == reads);   // refused before the engine is read
    boardBusPower(false);                              // twice: counted once
    slow = 5;
    boardBusPower(true);
    boardBusPower(true);
    CHECK(votes == ((kBoot & kQup1Part) | hub::kClocks) && hub::clocked(gBus) && sm8750_gcc_branch_users[10] == 1);
  }
  sm8750_gcc_vote_owner = 0x41383330;                  // held elsewhere: the clocks stay for this sleep, and it is said
  const unsigned before = said;
  boardBusPower(false);
  CHECK((votes & hub::kClocks) == hub::kClocks && gBus.counted && said == before + 1);
  sm8750_gcc_vote_owner = 0;
  boardBusPower(true);
  CHECK(hub::clocked(gBus) && sm8750_gcc_branch_users[10] == 1);
  printf("bus_power: PASS (%u checks: no bus, two sleeps, a held word)\n", checks);
}
