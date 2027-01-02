// SPDX-License-Identifier: BSD-2-Clause-Patent
// A tablet whose memory is wrong above some gear of the DRAM (docs/drivers/ddr-gears.md): with piano-ddr-max=MHZ on macOS's line the
// always-on processor (AOP) leaves every faster gear out from here on, before the kernel is read into memory.
//
// The boot firmware leaves the DRAM at a gear of its own choice, and macOS's drivers vote only some seconds after this. Until then the
// kernel, its page tables and the list of free pages would be written at a gear that loses writes. The AOP's own limit holds for the
// votes of every processor, not only for ours, and until the next reset of the SoC. Without the word nothing is read or written here.
#ifndef PIANO_DDR_HOLD_H
#define PIANO_DDR_HOLD_H
#include "Sm8750AossQmp.h"

#ifndef PIANO_DDR_MAPPED   // the host test has its own
#define PIANO_DDR_AOSS          0x0c300000ULL   // the message RAM shared with the AOP (qcom,aoss-qmp)
#define PIANO_DDR_IPCC          0x00406000ULL   // its doorbell
#define PIANO_DDR_MAPPED(Page)  ExtraRamDevicePage ((Page), TRUE)   // DarwinBoot.c: this page as device memory
#endif

// The gears in MHz, as in Sm8750Rpmh.c and memory_check.py. A number that is none of them is ignored, as the kernel does.
STATIC CONST UINT16 mPianoDdrMhz[] = {547, 1353, 1555, 1708, 2092, 2736, 3187, 3686, 4224, 4761};

// piano-ddr-max of LINE, 0 without one: the first such word counts, as for the kernel.
STATIC
UINT32
PianoDdrMax (IN CONST CHAR8 *Line)
{
  STATIC CONST CHAR8 Name[] = "piano-ddr-max=";
  while (*Line != 0) {
    UINTN Same = 0;
    while ((Same < sizeof (Name) - 1) && (Line[Same] == Name[Same])) { Same++; }
    if (Same == sizeof (Name) - 1) {
      UINT32 Mhz = 0;
      for (Line += Same; (*Line >= '0') && (*Line <= '9') && (Mhz < 10000); Line++) { Mhz = Mhz * 10 + (UINT32)(*Line - '0'); }
      for (UINTN Gear = 0; Gear < sizeof (mPianoDdrMhz) / sizeof (mPianoDdrMhz[0]); Gear++) {
        if (((*Line == 0) || (*Line == ' ')) && (Mhz == mPianoDdrMhz[Gear])) { return Mhz; }
      }
      return 0;
    }
    while ((*Line != 0) && (*Line != ' ')) { Line++; }
    while (*Line == ' ') { Line++; }
  }
  return 0;
}

STATIC
uint32_t
PianoDdrRead (void *Base, uint32_t Offset)
{
  return *(volatile UINT32 *)((UINTN)Base + Offset);
}

STATIC
void
PianoDdrWrite (void *Base, uint32_t Offset, uint32_t Value)
{
  *(volatile UINT32 *)((UINTN)Base + Offset) = Value;
#if defined (__aarch64__)
  __asm__ volatile ("dsb sy" ::: "memory");
#endif
}

STATIC
void
PianoDdrWait (void *Base, unsigned Microseconds)
{
  (VOID)Base;
  gBS->Stall (Microseconds);
}

// No boot fails for this: when the AOP does not take the message, macOS starts with the limit that its drivers put on their own votes.
// "capped" keeps the slower gears in use; "fixed", which the maintenance Linux sends for its test, would hold the DRAM at this one.
STATIC
VOID
PianoDdrHold (IN CONST CHAR8 *CommandLine)
{
  STATIC CONST CHAR8 Text[] = "{class: ddr, res: capped, val: ";
  CONST UINT32       Mhz = PianoDdrMax (CommandLine);
  char               Message[Sm8750AossQmpMessageBytes];
  UINTN              Length = 0;
  Sm8750AossQmp      Qmp;
  Sm8750AossQmpIo    Ram = {(void *)(UINTN)PIANO_DDR_AOSS, PianoDdrRead, PianoDdrWrite, PianoDdrWait};
  Sm8750AossQmpIo    Bell = {(void *)(UINTN)PIANO_DDR_IPCC, PianoDdrRead, PianoDdrWrite, PianoDdrWait};
  int                Result;

  if (Mhz == 0) { return; }
  if (!PIANO_DDR_MAPPED (PIANO_DDR_AOSS) || !PIANO_DDR_MAPPED (PIANO_DDR_IPCC)) {
    DEBUG ((DEBUG_ERROR, "DARWINBOOT: DDR not limited to %u MHz: the AOP's mailbox is not mapped\n", Mhz));
    return;
  }
  while (Text[Length] != 0) { Message[Length] = Text[Length]; Length++; }
  for (UINT32 Digit = (Mhz >= 1000) ? 1000 : 100; Digit != 0; Digit /= 10) { Message[Length++] = (char)('0' + Mhz / Digit % 10); }
  Message[Length++] = '}';
  Message[Length] = 0;
  Sm8750AossQmpInit (&Qmp, &Ram, Sm8750AossQmpMsgramBytes, &Bell);
  Result = Sm8750AossQmpSend (&Qmp, Message);
  DEBUG ((DEBUG_ERROR, "DARWINBOOT: DDR limited to %u MHz by the AOP: %d, step %u\n", Mhz, Result, Qmp.step));
}

#endif
