// SPDX-License-Identifier: GPL-2.0-or-later
// Dio4485.h: every setting of the SBU pair from every other one, D+/D- untouched, the bus back as it was found, and what a chip that does
// not answer leaves behind.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoDwc3 -I../../include dio4485_host.cpp -o /tmp/dio4485_host && /tmp/dio4485_host
#include "BoardModel.h"
#include <cstring>
using namespace boardmodel;

int main()
{
  const Aux all[] = {Aux::off, Aux::normal, Aux::reverse};
  Board b;
  Hal hal{b};
  b.gccLocked = [&] { return hal.locked; };
  dio4485::Switch<Hal> sw(hal);
  // Two starts of the word: PianoTouch counts on the wrapper (awake), and nobody does (the boot chain's clocks, one of them this engine's).
  const auto touch = [&](bool on) {
    using namespace pianogcc;
    b.regs[dio4485::kVote] = on ? taken(sm8750_gcc_branch_users, b.regs[dio4485::kVote], kQup1 | qup1Engine(2)) :
                                  given(sm8750_gcc_branch_users, b.regs[dio4485::kVote], kQup1 | qup1Engine(2), kQup1Engines);
  };
  touch(true);
  auto found = b.regs;
  for (const Aux from : all)
    for (const Aux to : all) {
      CHECK(!sw.route(from) && b.sbu() == from);
      CHECK(!sw.route(to) && b.sbu() == to);
      CHECK((b.mux[4] & 0x98) == 0x98 && (b.mux[5] & 0x18) == 0x18);
    }
  for (const auto &[reg, value] : found) CHECK(b.regs[reg] == value);   // the votes, the clock root and the pins, as found
  CHECK(b.geniIrq == 0 && !hal.locked);

  // A chip that does not acknowledge: the pair stays as it was, the bus goes back all the same, and the next setting works.
  CHECK(!sw.route(Aux::normal));
  b.nack = true;
  CHECK(!strcmp(sw.route(Aux::reverse), "the I2C bus or the chip") && b.sbu() == Aux::normal);
  for (const auto &[reg, value] : found) CHECK(b.regs[reg] == value);
  b.nack = false;
  CHECK(!sw.route(Aux::reverse) && b.sbu() == Aux::reverse);

  // Another driver holds the vote word: nothing is written to it.
  hal.lockOk = false;
  CHECK(sw.route(Aux::off) && b.sbu() == Aux::reverse && b.regs[dio4485::kVote] == found[dio4485::kVote]);
  hal.lockOk = true;
  CHECK(!sw.route(Aux::off) && b.sbu() == Aux::off);
  // A chip that is not a DIO4485 is not written.
  b.mux[0] = 0x09;
  const unsigned stores = b.muxStores;
  CHECK(sw.route(Aux::normal) && b.muxStores == stores);
  b.mux[0] = 0xf6;

  // PianoTouch gone to sleep: the setting takes the wrapper's clocks itself and leaves none of them on. The engine the boot chain left
  // on is off after the first setting too.
  touch(false);
  CHECK(b.regs[dio4485::kVote] == Board::kOthers);
  CHECK(!sw.route(Aux::reverse) && b.sbu() == Aux::reverse && b.regs[dio4485::kVote] == Board::kOthers);
  b.regs[dio4485::kVote] |= Board::kSe3 | Board::kWrap;
  b.regs[dio4485::kRcg + 4] = dio4485::kRcgXo;   // a clock root cannot be changed while the engine runs on it
  CHECK(!sw.route(Aux::off) && b.sbu() == Aux::off && b.regs[dio4485::kVote] == Board::kOthers);
  // PianoTouch leaves in the middle of a setting (between two bytes): the engine keeps its clocks (qupRead and qupWrite check every
  // access), and the last one turns them off.
  touch(true);
  unsigned steps = 0;
  b.onMuxByte = [&] { if (++steps == 2) touch(false); };
  CHECK(!sw.route(Aux::normal) && b.sbu() == Aux::normal && steps > 2 && b.regs[dio4485::kVote] == Board::kOthers);
  b.onMuxByte = nullptr;
  for (const uint8_t n : sm8750_gcc_branch_users) CHECK(!n);
  std::puts("dio4485: ok");
}
