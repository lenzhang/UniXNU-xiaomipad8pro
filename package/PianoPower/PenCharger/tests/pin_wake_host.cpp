// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// One thread waiting for all eight dock pins: the shipping summary handler (PianoIrq.h, cut by run-pen-host.sh into pin_wake.inc)
// over memory in place of the TLMM. Any of the pins moves the first one's wake-up word; another driver's pin keeps its own.
#include <cstdint>
#include <cstdio>
#include <vector>
#include "PianoIrq.h"

namespace pianoirq {
namespace {
inline uint32_t rd32(uintptr_t a) {return *reinterpret_cast<volatile uint32_t *>(a);}
inline void wr32(uintptr_t a, uint32_t v) {*reinterpret_cast<volatile uint32_t *>(a) = v;}
inline void dsb() {}
inline void bump(volatile uint64_t &counter) {counter = counter + 1;}
std::vector<const volatile uint32_t *> gWoken;
inline void kick(volatile uint32_t *gen) {*gen = *gen + 1; gWoken.push_back(gen);}
struct SpiLine {bool stray() {return false;}};
#include "pin_wake.inc"
}
}

int main()
{
  using namespace pianoirq::tlmm;
  std::vector<uint32_t> block(kBytes / 4);
  owner().va = reinterpret_cast<uintptr_t>(block.data());
  Shared s = {};
  unsigned checks = 0, failures = 0;
  const auto check = [&](bool ok, const char *what) {++checks; if (!ok) {++failures; std::printf("  FAILED %s\n", what);}};
  // PianoKeyboard, PianoTouch, then the dock's eight, as Pin::open and Pin::follow leave the table.
  const unsigned gpio[] = {97, 162, 78, 200, 196, 201, 197, 55, 59, 11};
  constexpr unsigned kFirst = 2, kPins = sizeof gpio / sizeof gpio[0];
  static_assert(kPins <= kSlots);
  for (unsigned i = 0; i < kPins; ++i) {
    s.gpio1[i] = gpio[i] + 1;
    s.masked[i] = 0x300;
    s.wakeSlot[i] = i < kFirst ? i : kFirst;
  }
  for (unsigned i = 0; i < kPins; ++i) {
    uint32_t *page = &block[gpio[i] * kStride / 4];
    page[kIntrCfg / 4] = 0x300 | kCfgEnable;
    page[kIntrStatus / 4] = 1;
    pianoirq::gWoken.clear();
    summaryHandler(&s);
    check(pianoirq::gWoken == std::vector<const volatile uint32_t *>{&s.gen[i < kFirst ? i : kFirst]}, "the word that moves");
    check(page[kIntrCfg / 4] == 0x300, "the pin is masked");
    page[kIntrStatus / 4] = 0;
  }
  check(!s.strays && s.entries == kPins, "no stray");
  std::printf("pin_wake_host: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
