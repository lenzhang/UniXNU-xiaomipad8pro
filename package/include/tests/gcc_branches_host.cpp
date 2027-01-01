// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoGccBranches.h: the counted votes of GCC + 0x52008, from the word tablet 1 slept with (0xb3c2580, trial 2 of W-522).
#include "PianoGccBranches.h"
#include <stdio.h>
#include <string.h>

using namespace pianogcc;

static int failures;
#define CHECK(c) do { if (!(c)) { printf("gcc_branches: line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

int main()
{
  constexpr uint32_t kFound = 0x0b3c2580, kTouch = kQup1 | qup1Engine(2), kAudio = kHub | hubEngine(0), kSwitch = kQup1 | qup1Engine(3);
  // Every bit of the word has an owner here: the two counted drivers' and the boot chain's three engines.
  static_assert(kFound == (kTouch | kAudio | qup1Engine(3) | qup1Engine(5) | hubEngine(3)));
  static_assert(kTouch == 0x13c0000 && kAudio == 0x580 && kHubEngines == 0x3fc00 && kQup1Engines == 0x1fc00000);
  uint8_t users[32] = {};

  // Both take what the boot chain left on: the word does not change.
  uint32_t word = taken(users, kFound, kTouch);
  word = taken(users, word, kAudio);
  CHECK(word == kFound);
  // Touch leaves: QUP1 goes with its two unclaimed engines, the hub stays whole.
  uint32_t asleep = given(users, word, kTouch, kQup1Engines);
  CHECK(asleep == (kAudio | hubEngine(3)));
  asleep = given(users, asleep, kAudio, kHubEngines);
  CHECK(!asleep);
  for (const uint8_t n : users) CHECK(!n);
  // Another word's owner is never touched: bits outside the two wrappers stay.
  CHECK(given(users, 0x240u | kFound, kTouch, kQup1Engines) == (0x240u | kAudio | hubEngine(3)));

  // The wake: each takes its own, the unclaimed engines stay off.
  word = taken(users, taken(users, 0, kAudio), kTouch);
  CHECK(word == (kAudio | kTouch));

  // The USB-C switch in the middle of a setting while touch goes to sleep: the wrapper and its engine stay until it is done, in either order.
  word = taken(users, word, kSwitch);
  word = given(users, word, kTouch, kQup1Engines);
  CHECK(word == (kAudio | kSwitch));
  word = given(users, word, kSwitch, 0);
  CHECK(word == kAudio);
  word = taken(users, word, kSwitch);
  word = taken(users, word, kTouch);
  word = given(users, word, kSwitch, 0);
  CHECK(word == (kAudio | kTouch));

  // More given than taken, and a count at its end, do not wrap.
  word = given(users, given(users, word, kTouch, 0), kTouch, 0);
  CHECK(word == kAudio);
  memset(users, UINT8_MAX, sizeof users);
  taken(users, 0, UINT32_MAX);
  for (const uint8_t n : users) CHECK(n == UINT8_MAX);

  if (failures) return 1;
  puts("gcc_branches: PASS (the word of trial 2, two owners asleep and awake, a setting across a sleep, counts at their ends)");
  return 0;
}
