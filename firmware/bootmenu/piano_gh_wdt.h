// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pre-XNU boot guard in the FD: the Gunyah SMCCC hypervisor watchdog, the same
// service k27 0056/0063 use (same function ids and timings, copied there). The
// FD arms it at DeviceBootManager entry with SDAM 0x48 restart reason = 2
// (bootloader), so a pre-XNU hang bites (32 s) and lands in ABL fastboot. Ping
// only at progress points, never from a periodic timer event. Disarm on every
// non-XNU handoff and restore the restart reason, so a later unrelated reset
// does not park the tablet in fastboot.
//
// The watchdog state lives in the hypervisor, which restarts on reset. The
// one-shot stage byte therefore lives in PMIC SDAM instead: the next FD reads
// and logs it before clearing it and stamping its own AfterConsole stage.
// UEFI runs as the same EL1 guest XNU does, so the FD drives the watchdog with
// the same SMCCC calls.
#ifndef PIANO_GH_WDT_H
#define PIANO_GH_WDT_H

#include <stdint.h>

/* k27 0056/0063: Gunyah vendor-hypervisor watchdog service. */
#define GH_WDT_CONTROL  0x86000005ULL
#define GH_WDT_STATUS   0x86000006ULL
#define GH_WDT_PING     0x86000007ULL
#define GH_WDT_SET_TIME 0x86000008ULL
#define GH_WDT_BARK_MS  30000u
#define GH_WDT_BITE_MS  32000u   /* at most 0x8000 ms */

/* ABL restart reason: SID 0 SDAM 0x7100 byte 0x48, bits 1-7 (2 = bootloader,
   the k27 0057 value ABL honours across a watchdog bite). Bit 0 is preserved. */
#define GH_RESTART_CELL       0x48u
#define GH_RESTART_BOOTLOADER 2u
#define GH_RESTART_NORMAL     0u

/* Retained pre-XNU progress: SID 0 SDAM 0x7100 byte 0x71. Zero or one of our
 * stage codes may be replaced; any other non-zero byte is foreign and is never
 * written. The next FD logs the old byte before clearing it and stamping 0x01. */
#define GH_STAGE_CELL         0x71u

/* SPMI arbiter raw channels, the same map as piano_fw_halt.h and PianoBootFlag.c. */
#define GH_SPMI_CORE ((uintptr_t)0x0c400000)
#define GH_SPMI_CNFG ((uintptr_t)0x0c42d000)
#define GH_SPMI_OBSV ((uintptr_t)0x0c440000)
#define GH_SPMI_CHNL ((uintptr_t)0x0c500000)
#define GH_SDAM_PPID 0x071u

#ifdef PIANO_GH_WDT_HOST
/* Host harness (fake HVC and fake SPMI memory, provided by the test binary;
   the picker mock tests define the no-op defaults). */
extern int64_t PianoGhWdtHostSmc (uint64_t Fn, uint64_t A1, uint64_t A2);
extern uint32_t PianoGhWdtHostRead (uintptr_t Addr);
extern void PianoGhWdtHostWrite (uintptr_t Addr, uint32_t Val);
#define PianoGhSmc(Fn, A1, A2) PianoGhWdtHostSmc ((Fn), (A1), (A2))
#define PianoGhRd(Addr) PianoGhWdtHostRead (Addr)
#define PianoGhWr(Addr, Val) PianoGhWdtHostWrite ((Addr), (Val))
#else
static inline uint64_t PianoGhSmc (uint64_t Fn, uint64_t A1, uint64_t A2)
{
    register uint64_t x0 __asm__("x0") = Fn;
    register uint64_t x1 __asm__("x1") = A1;
    register uint64_t x2 __asm__("x2") = A2;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                       "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    return x0;
}
static inline uint32_t PianoGhRd (uintptr_t Addr)
{
    return *(volatile uint32_t *)Addr;
}
static inline void PianoGhWr (uintptr_t Addr, uint32_t Val)
{
    *(volatile uint32_t *)Addr = Val;
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif

/* Poll the arbiter's done/error bits, channel[2] (the PianoFwWait shape: a
   tight loop, no boot-services dependency). 0 = done without error. */
static inline int PianoGhPoll (uintptr_t Ch)
{
    for (unsigned i = 0; i < 1000; ++i) {
        uint32_t st = PianoGhRd (Ch + 8u);
        if (st & 1u) {
            return (st & 0xEu) ? -1 : 0;
        }
    }
    return -2;
}

/* The SDAM 0x7100 APID, preferring EE 0's mapping (PianoSpmiFindPpid's walk). */
static inline int PianoGhFindSdam (void)
{
    if ((PianoGhRd (GH_SPMI_CORE) >> 28) != 7) {
        return -1;
    }
    uint32_t count = PianoGhRd (GH_SPMI_CORE + 4u) & 0x7ffu;
    if (count == 0 || count > 1024) {
        return -1;
    }
    int apid = -1;
    int foundEe0 = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t map = PianoGhRd (GH_SPMI_CORE + 0x2000u + 4u * i);
        if (map == 0 || (((map >> 8) & 0xfff) != GH_SDAM_PPID)) {
            continue;
        }
        int isEe0 = (PianoGhRd (GH_SPMI_CNFG + 4u * i) & 7) == 0;
        if (apid < 0 || (isEe0 && !foundEe0)) {
            apid = (int)i;
            foundEe0 = isEe0;
        }
    }
    return apid;
}

static inline int PianoGhRead8 (int Apid, uint8_t Offset, uint8_t *Val)
{
    if (Apid < 0) {
        return -1;
    }
    uintptr_t Ch = GH_SPMI_OBSV + (uintptr_t)0x20 * (uintptr_t)Apid;
    for (int t = 0; t < 5; ++t) {
        PianoGhWr (Ch, (1u << 27) | ((uint32_t)Offset << 4));
        if (PianoGhPoll (Ch) == 0) {
            *Val = (uint8_t)PianoGhRd (Ch + 0x18u);
            return 0;
        }
    }
    return -1;
}

static inline int PianoGhWrite8 (int Apid, uint8_t Offset, uint8_t Val)
{
    if (Apid < 0) {
        return -1;
    }
    uintptr_t Ch = GH_SPMI_CHNL + (uintptr_t)0x1000 * (uintptr_t)Apid;
    PianoGhWr (Ch + 0x10u, Val);
    PianoGhWr (Ch, (uint32_t)Offset << 4);   /* write command: bit 27 clear */
    return PianoGhPoll (Ch);
}

static inline int PianoGhWdtStageKnown (uint8_t Stage)
{
    return Stage == 0x00u || Stage == 0x01u ||
           (Stage >= 0x10u && Stage <= 0x13u) ||
           (Stage >= 0x21u && Stage <= 0x27u) || Stage == 0x30u;
}

/* Read the previous boot's retained evidence without changing any cell. The
 * caller logs these values, then calls PianoGhWdtClearStage (*Stage) before its
 * first new stamp. 0xff marks a value that could not be read. */
static inline int PianoGhWdtReadPrevious (uint8_t *Stage, uint8_t *Site,
                                          uint8_t *Reason, uint8_t *Guard)
{
    if (Stage == 0 || Site == 0 || Reason == 0 || Guard == 0) {
        return -1;
    }
    *Stage = *Site = *Reason = *Guard = 0xffu;
    int apid = PianoGhFindSdam ();
    if (apid < 0) {
        return -1;
    }
    if (PianoGhRead8 (apid, GH_STAGE_CELL, Stage) != 0 ||
        PianoGhRead8 (apid, 0x70u, Site) != 0 ||
        PianoGhRead8 (apid, GH_RESTART_CELL, Reason) != 0 ||
        PianoGhRead8 (apid, 0x4au, Guard) != 0) {
        return -1;
    }
    return 0;
}

/* Clear only a value the reader actually returned. In particular, a foreign
 * non-zero stage byte is left untouched and suppresses all later stage writes. */
static inline int PianoGhWdtClearStage (uint8_t Old)
{
    if (!PianoGhWdtStageKnown (Old)) {
        return -1;
    }
    if (Old == 0) {
        return 0;
    }
    int apid = PianoGhFindSdam ();
    return PianoGhWrite8 (apid, GH_STAGE_CELL, 0);
}

/* RMW the restart reason: bit 0 kept, bits 1-7 set, read-back verified. */
static inline int PianoGhSetRestartReason (uint8_t Reason)
{
    int apid = PianoGhFindSdam ();
    if (apid < 0) {
        return -1;
    }
    uint8_t old;
    if (PianoGhRead8 (apid, GH_RESTART_CELL, &old) != 0) {
        return -1;
    }
    uint8_t next = (uint8_t)((old & 1u) | (uint8_t)(Reason << 1));
    if (PianoGhWrite8 (apid, GH_RESTART_CELL, next) != 0) {
        return -1;
    }
    uint8_t back;
    if (PianoGhRead8 (apid, GH_RESTART_CELL, &back) != 0 || back != next) {
        return -1;
    }
    return 0;
}

/* Arm at the FD's entry: restart reason = bootloader, then the watchdog with
   the 0056 timing (bark 30 s, bite 32 s, CONTROL 3). Returns whether the
   hypervisor accepted it; the reason is set either way (a reset from here is
   meant to land in fastboot regardless). */
static inline int PianoGhWdtArm (void)
{
    (void)PianoGhSetRestartReason (GH_RESTART_BOOTLOADER);
    if (PianoGhSmc (GH_WDT_STATUS, 0, 0) < 0) {
        return 0;
    }
    if (PianoGhSmc (GH_WDT_SET_TIME, GH_WDT_BARK_MS, GH_WDT_BITE_MS) != 0) {
        return 0;
    }
    if (PianoGhSmc (GH_WDT_CONTROL, 3, 0) != 0) {
        return 0;
    }
    return 1;
}

/* Stamp a one-shot pre-XNU stage. Read first so a foreign owner of the shared
 * SDAM cell is never overwritten; an unrecognised old byte disables stamping. */
static inline int PianoGhWdtStage (uint8_t Stage)
{
    if (Stage == 0 || !PianoGhWdtStageKnown (Stage)) {
        return -1;
    }
    int apid = PianoGhFindSdam ();
    if (apid < 0) {
        return -1;
    }
    uint8_t old;
    if (PianoGhRead8 (apid, GH_STAGE_CELL, &old) != 0 ||
        !PianoGhWdtStageKnown (old)) {
        return -1;
    }
    if (old == Stage) {
        return 0;
    }
    return PianoGhWrite8 (apid, GH_STAGE_CELL, Stage);
}

/* Ping at a progress point. Harmless while the watchdog is unarmed (the guard
   arms in the DXE; the picker is a separate binary and cannot carry the state,
   so every progress point pings and an unarmed PING is ignored). */
static inline void PianoGhWdtPing (void)
{
    (void)PianoGhSmc (GH_WDT_PING, 0, 0);
}

/* End the pre-XNU window: disable the watchdog and put the restart reason back
   to normal, so a later unrelated reset does not land in ABL fastboot. */
static inline void PianoGhWdtDisarm (void)
{
    (void)PianoGhSmc (GH_WDT_CONTROL, 2, 0);
    (void)PianoGhSetRestartReason (GH_RESTART_NORMAL);
}

static inline int PianoGhWdtArgsHold (const char *Args, const char *Name)
{
    if (Args == 0 || Name == 0 || Name[0] == '\0') {
        return 0;
    }
    uint64_t len = 0;
    while (Name[len] != '\0') {
        ++len;
    }
    for (uint64_t i = 0; Args[i] != '\0'; ++i) {
        uint64_t j = 0;
        while (j < len && Args[i + j] == Name[j]) {
            ++j;
        }
        if (j == len) {
            return 1;
        }
    }
    return 0;
}

/* The XNU paths that take the same watchdog over early (k27 0056/0063): with
   either boot arg present, DarwinBoot keeps the guard armed across the jump. */
static inline int PianoGhWdtXnuTakesOver (const char *Args)
{
    return PianoGhWdtArgsHold (Args, "piano-boot-guard") ||
           PianoGhWdtArgsHold (Args, "piano-reset-after");
}

#endif
