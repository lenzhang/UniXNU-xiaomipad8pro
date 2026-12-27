// SPDX-License-Identifier: GPL-2.0-or-later
// In place of PianoUsbHost's Mmio.h: the mapped addresses are the test's board (Kernel.h).
#pragma once
#include <stdint.h>
uint32_t rd32(uintptr_t a);
void wr32(uintptr_t a, uint32_t v);
inline void dsb() {}
