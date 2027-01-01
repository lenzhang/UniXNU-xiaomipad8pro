// SPDX-License-Identifier: BSD-2-Clause-Patent
// The gears of the DRAM that this tablet must not use (docs/drivers/ddr-gears.md): the installer writes them as two words of macOS's entry
// in the boot menu, piano-ddr-skip=MHZ (the one gear Android leaves out on this tablet) and piano-ddr-max=MHZ (what its memory test settled
// at). Without them nothing changes.
#pragma once
#include <mach/boolean.h>
#include "../PianoA830/adreno830/platform/sm8750/Sm8750Rpmh.h"

extern "C" boolean_t PE_parse_boot_argn(const char *, void *, int);

// The two words as the boot line has them, 0 without.
struct PianoDdrGears {
  uint32_t skip = 0, max = 0;
};

// Every driver that votes for the DRAM calls it before its first vote, with what the command DB says of MC0. Not inlined: its callers' stack
// frames are near the limit.
[[gnu::noinline]] inline PianoDdrGears pianoDdrGears(uint32_t address, uint32_t unit, uint16_t width)
{
  PianoDdrGears asked;
  if (!PE_parse_boot_argn("piano-ddr-skip", &asked.skip, sizeof asked.skip)) asked.skip = 0;
  if (!PE_parse_boot_argn("piano-ddr-max", &asked.max, sizeof asked.max)) asked.max = 0;
  PianoDdrGears used = asked;
  if (asked.skip || asked.max) Sm8750RpmhDdrLeaveOut(address, unit, width, &used.skip, &used.max);
  return asked;
}
