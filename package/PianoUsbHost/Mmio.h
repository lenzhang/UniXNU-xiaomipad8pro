// SPDX-License-Identifier: GPL-2.0-or-later
// PianoUsbHost's register accesses. Explicit ldr/str: a store's value always in a register, never the zero register (Qualcomm's trapped
// MMIO). In a file of its own: the port's replay (tests/replay) puts its board here.
#pragma once
#include <stdint.h>

inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }
