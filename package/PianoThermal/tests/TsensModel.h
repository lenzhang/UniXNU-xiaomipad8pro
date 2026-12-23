// SPDX-License-Identifier: GPL-2.0-or-later
// The host model of the four TSENS controllers and their threshold interrupts, for uplow_host.cpp and thermal_events.cpp:
// thresholds compared with each sensor's temperature, TM_Sn_STATUS's UPPER/LOWER bits, the up/low mask and clear, an optional
// status latch, TM_INT_EN, and a level-triggered line per controller that calls the handler while it is up, unmasked, attached and
// delivered (and not while the thread holds the mask lock). kEnv is TsensIrq.h's view of it, kIo Tsens.h's.
#ifndef PIANO_THERMAL_TESTS_TSENS_MODEL_H
#define PIANO_THERMAL_TESTS_TSENS_MODEL_H
#include "TsensIrq.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace pianothermal;
using namespace pianothermal::uplow;

// ------------------------------------------------------------------------------------------------------------- the model
// As the boot consoles show them: the hardware's reset value, no threshold in reach.
constexpr int32_t kFoundLower = -2047, kFoundUpper = 2047;

struct Model {
  struct Ctl {
    int32_t temp[kMaxSensors] = {};
    bool valid[kMaxSensors] = {};
    bool stuckUpper[kMaxSensors] = {};
    uint32_t word[kMaxSensors] = {};
    uint32_t mask = 0, clear = 0, intEn = 7, latch = 0;
    bool mapped = true, attached = false, gicOff = false, deliver = true, maskIgnored = false, attachFails = false;
    unsigned dropRecords = 0;   // the handler runs, but its record (and wake-up) is lost, this many times
    uint32_t events = 0;
    uint64_t handled = 0, strays = 0;
    pianoirq::StormGuard guard = pianoirq::stormGuard(100, 2000);
  } ctl[kControllers];
  // TM_UPPER_LOWER_INT_STATUS: not modelled (reads 0: the line follows the live status), a latch of the unmasked interrupts, or a
  // raw latch of every violated threshold, masked or not (the hardware's choice is not documented; the handler copes with all three)
  enum class Latch { none, interrupt, raw } latchMode = Latch::interrupt;
  bool locked = false, runaway = false, badWrite = false;
  void (*wake)() = nullptr;   // the handler's wake-up of the thread
  void (*elapse)(uint64_t ms) = nullptr;   // a wait of the thread, for a model with a clock of its own
  uint64_t nowMs = 1000;
  unsigned writes = 0;
  std::vector<std::string> notes;

  Model()
  {
    for (unsigned c = 0; c < kControllers; ++c)
      for (unsigned s = 0; s < kMap[c].count; ++s) {
        ctl[c].temp[s] = 400;
        ctl[c].valid[s] = true;
        ctl[c].word[s] = 0x5a000000u | encodeUpperLower(kFoundLower, kFoundUpper);   // found: bits above the fields, a wide window
      }
  }
  void all(int32_t deci)
  {
    for (unsigned c = 0; c < kControllers; ++c)
      for (unsigned s = 0; s < kMap[c].count; ++s) ctl[c].temp[s] = deci;
    settle();
  }
  // The controller as after a reset of its own: no thresholds, no enables, nothing masked.
  void reset(unsigned c)
  {
    Ctl &k = ctl[c];
    for (uint32_t &w : k.word) w = 0x5a000000u | encodeUpperLower(kFoundLower, kFoundUpper);
    k.mask = k.clear = k.intEn = k.latch = 0;
  }
  void set(unsigned c, unsigned s, int32_t deci)
  {
    ctl[c].temp[s] = deci;
    settle();
  }
  uint32_t statusOf(unsigned c, unsigned s) const
  {
    const Ctl &k = ctl[c];
    const Thresholds th = decodeThresholds(k.word[s], 0);
    uint32_t v = uint32_t(k.temp[s]) & 0xfff;
    if (k.valid[s]) v |= kStatusValid;
    if (k.temp[s] >= th.upperDeci || k.stuckUpper[s]) v |= kStatusUpper;
    if (k.temp[s] <= th.lowerDeci) v |= kStatusLower;
    return v;
  }
  uint32_t violated(unsigned c) const
  {
    uint32_t v = 0;
    for (unsigned s = 0; s < kMap[c].count; ++s) v |= violatedBits(statusOf(c, s), s);
    return v;
  }
  bool asserted(unsigned c) const
  {
    const Ctl &k = ctl[c];
    if ((k.intEn & 7) != 7) return false;
    if (k.maskIgnored) return true;
    return (((latchMode != Latch::none ? k.latch : 0u) | violated(c)) & ~k.mask & ourBits(kMap[c].count)) != 0;
  }
  void convert(unsigned c)
  {
    if (latchMode == Latch::interrupt) ctl[c].latch |= violated(c) & ~ctl[c].clear & ~ctl[c].mask;
    else if (latchMode == Latch::raw) ctl[c].latch |= violated(c) & ~ctl[c].clear;
  }
  uint32_t read(unsigned c, uint32_t off)
  {
    const Ctl &k = ctl[c];
    if (!k.mapped) return 0xffffffffu;
    if (off == kTmIntEn) return k.intEn;
    if (off == kTmUpLowIntStatus) return latchMode != Latch::none ? k.latch : 0;
    if (off == kTmUpLowIntClear) return k.clear;
    if (off == kTmUpLowIntMask) return k.mask;
    if (off >= kTmUpLowThreshold && off < kTmUpLowThreshold + 4 * kMaxSensors) return k.word[(off - kTmUpLowThreshold) / 4];
    if (off >= kTmStatus && off < kTmStatus + 4 * kMaxSensors) return statusOf(c, (off - kTmStatus) / 4);
    return 0;
  }
  void write(unsigned c, uint32_t off, uint32_t v)
  {
    Ctl &k = ctl[c];
    ++writes;
    if (off == kTmIntEn) k.intEn = v;
    else if (off == kTmUpLowIntClear) {
      k.clear = v;
      k.latch &= ~v;
    } else if (off == kTmUpLowIntMask) k.mask = v;
    else if (off >= kTmUpLowThreshold && off < kTmUpLowThreshold + 4 * kMaxSensors && (off & 3) == 0) k.word[(off - kTmUpLowThreshold) / 4] = v;
    else badWrite = true;   // the critical thresholds/interrupts, SROT, anything else: never
    convert(c);
    if (!locked) pump();
  }
  void settle()
  {
    for (unsigned c = 0; c < kControllers; ++c) convert(c);
    if (!locked) pump();
  }
  // The level line: the handler runs while a controller's line is up, attached, enabled at the GIC and delivered.
  void pump()
  {
    for (unsigned guard = 0; guard < 20000; ++guard) {
      bool ran = false;
      for (unsigned c = 0; c < kControllers; ++c) {
        Ctl &k = ctl[c];
        if (!k.attached || k.gicOff || !k.deliver || !asserted(c)) continue;
        handler(c);
        ran = true;
      }
      if (!ran) return;
    }
    runaway = true;
  }
  void handler(unsigned c);
  void advance(uint64_t ms)
  {
    nowMs += ms;
    settle();
  }
};

static Model *gModel;
static Model::Latch gLatch = Model::Latch::interrupt;
static uint32_t regRead(void *, unsigned c, uint32_t off) { return gModel->read(c, off); }
static void regWrite(void *, unsigned c, uint32_t off, uint32_t v) { gModel->write(c, off, v); }
static const Regs kRegs = {nullptr, regRead, regWrite};

// The kernel handler's shape (PianoThermalIrq.cpp): service under the lock, record and wake, or count a stray (storm guard).
void Model::handler(unsigned c)
{
  Ctl &k = ctl[c];
  const Serviced sv = service(kRegs, c, kMap[c].count);
  if (sv.bits) {
    ++k.handled;
    if (k.dropRecords) {
      --k.dropRecords;
      return;
    }
    k.events |= sv.bits;
    if (wake) wake();
    return;
  }
  ++k.strays;
  if (k.guard.stray(nowMs)) {
    k.gicOff = true;
    if (wake) wake();
  }
}

static bool envMapped(void *, unsigned c) { return gModel->ctl[c].mapped; }
static uintptr_t envLock(void *)
{
  gModel->locked = true;
  return 0;
}
static void envUnlock(void *, uintptr_t)
{
  gModel->locked = false;
  gModel->pump();
}
static uint32_t envTake(void *, unsigned c)
{
  const uint32_t e = gModel->ctl[c].events;
  gModel->ctl[c].events = 0;
  return e;
}
static uint32_t envPeek(void *, unsigned c) { return gModel->ctl[c].events; }
static bool envWait(void *, unsigned c, uint32_t bits, uint32_t ms)
{
  for (uint32_t t = 0; t <= ms; ++t) {
    gModel->pump();
    if (gModel->ctl[c].events & bits) {
      gModel->ctl[c].events &= ~bits;                    // the other bits stay for the step
      return true;
    }
    if (gModel->elapse) gModel->elapse(1);
    else gModel->nowMs += 1;
  }
  return false;
}
static bool envAttach(void *, unsigned c)
{
  if (gModel->ctl[c].attachFails) return false;
  gModel->ctl[c].attached = true;
  gModel->pump();
  return true;
}
static bool envLineLive(void *, unsigned c) { return !gModel->ctl[c].gicOff; }
static void envDisable(void *, unsigned c) { gModel->ctl[c].gicOff = true; }
static uint64_t envCount(void *, unsigned c) { return gModel->ctl[c].handled; }
static uint64_t envNow(void *) { return gModel->nowMs; }
static void envNote(void *, const char *fmt, ...)
{
  auto line = std::make_unique<char[]>(600);
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line.get(), 600, fmt, ap);
  va_end(ap);
  gModel->notes.emplace_back(line.get());
  if (std::getenv("UPLOW_VERBOSE")) std::printf("  [%llu] %s\n", (unsigned long long)gModel->nowMs, line.get());
}
static const Env kEnv = {nullptr, kRegs, envMapped, envLock, envUnlock, envTake, envPeek, envWait, envAttach, envLineLive, envDisable, envCount,
                         envNow, envNote};

static uint32_t ioRead(void *, unsigned c, uint32_t off) { return gModel->read(c, off); }
static bool ioMapped(void *, unsigned c) { return gModel->ctl[c].mapped; }
static const TsensIo kIo = {nullptr, ioRead, ioMapped};

#endif
