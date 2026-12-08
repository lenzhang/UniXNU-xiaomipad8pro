/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * piano_gh_wdt_test.c: fake-HVC/fake-SPMI harness for the FD's pre-XNU guard.
 * Proves: arm at entry writes SDAM 0x48 reason = 2 and issues the k27 0056 call
 * sequence (STATUS, SET_TIME bark 30000/bite 32000, CONTROL 3); a STATUS
 * refusal leaves the watchdog unarmed but the reason still set; ping is one
 * PING call; disarm is CONTROL 2 with the reason restored to normal (bit 0
 * kept) so a later reset does not land in fastboot; the XNU handoff keeps the
 * guard armed exactly when the merged boot args carry piano-boot-guard or
 * piano-reset-after; the SDAM walk prefers the EE 0 APID; failed raw writes are
 * detected (read-back verified) without breaking the arm.
 */
#include "../piano_gh_wdt.h"

#include <stdio.h>
#include <string.h>

enum { MAX_CALLS = 32 };

static int64_t calls_fn[MAX_CALLS];
static int64_t calls_a1[MAX_CALLS];
static int64_t calls_a2[MAX_CALLS];
static unsigned calls_count;

static int64_t status_ret = 0;
static int64_t settime_ret = 0;
static int64_t control_ret = 0;

static uint32_t fake_core[0x1000];
static uint32_t fake_cnfg[0x400];
static uint32_t fake_obs[0x800];
static uint32_t fake_chn[0x4000];
static uint8_t sdam[0x100];

static int last_write_apid = -1;
static int readback_stale = 0;
static int obs_error = 0;
static int chn_error = 0;

/* The four arbiter regions map onto the fake arrays by (addr - base) / 4. */
static uint32_t *fake_slot(uintptr_t addr)
{
    if (addr >= GH_SPMI_CORE && addr < GH_SPMI_CORE + sizeof(fake_core))
        return &fake_core[(addr - GH_SPMI_CORE) / 4];
    if (addr >= GH_SPMI_CNFG && addr < GH_SPMI_CNFG + sizeof(fake_cnfg))
        return &fake_cnfg[(addr - GH_SPMI_CNFG) / 4];
    if (addr >= GH_SPMI_OBSV && addr < GH_SPMI_OBSV + sizeof(fake_obs))
        return &fake_obs[(addr - GH_SPMI_OBSV) / 4];
    if (addr >= GH_SPMI_CHNL && addr < GH_SPMI_CHNL + sizeof(fake_chn))
        return &fake_chn[(addr - GH_SPMI_CHNL) / 4];
    return NULL;
}

int64_t PianoGhWdtHostSmc(uint64_t Fn, uint64_t A1, uint64_t A2)
{
    if (calls_count < MAX_CALLS) {
        calls_fn[calls_count] = (int64_t)Fn;
        calls_a1[calls_count] = (int64_t)A1;
        calls_a2[calls_count] = (int64_t)A2;
        ++calls_count;
    }
    if (Fn == GH_WDT_STATUS)
        return status_ret;
    if (Fn == GH_WDT_SET_TIME)
        return settime_ret;
    if (Fn == GH_WDT_CONTROL)
        return control_ret;
    return 0;
}

uint32_t PianoGhWdtHostRead(uintptr_t Addr)
{
    uint32_t *slot = fake_slot(Addr);
    return slot ? *slot : 0u;
}

void PianoGhWdtHostWrite(uintptr_t Addr, uint32_t Val)
{
    uint32_t *slot = fake_slot(Addr);
    if (!slot)
        return;
    if (Addr >= GH_SPMI_OBSV && (Addr - GH_SPMI_OBSV) % 0x20u == 0 && (Val & (1u << 27))) {
        /* read command: channel[0] of the observer window */
        unsigned offset = (Val >> 4) & 0xffu;
        unsigned apid = (unsigned)((Addr - GH_SPMI_OBSV) / 0x20u);
        fake_obs[apid * 8 + 2] = 1u | (obs_error ? 8u : 0u);
        fake_obs[apid * 8 + 6] = readback_stale ? sdam[offset] + 1u : sdam[offset];
    } else if (Addr >= GH_SPMI_CHNL && (Addr - GH_SPMI_CHNL) % 0x1000u == 0x10u) {
        /* the byte to write lands in channel[4] of the owner window */
        unsigned apid = (unsigned)((Addr - GH_SPMI_CHNL) / 0x1000u);
        fake_chn[apid * 0x1000 / 4 + 4] = Val;
    } else if (Addr >= GH_SPMI_CHNL && (Addr - GH_SPMI_CHNL) % 0x1000u == 0) {
        /* write command: apply the byte and mark channel[2] done */
        unsigned offset = (Val >> 4) & 0xffu;
        unsigned apid = (unsigned)((Addr - GH_SPMI_CHNL) / 0x1000u);
        last_write_apid = (int)apid;
        if (!chn_error)
            sdam[offset] = (uint8_t)fake_chn[apid * 0x1000 / 4 + 4];
        fake_chn[apid * 0x1000 / 4 + 2] = 1u | (chn_error ? 8u : 0u);
    }
    *slot = Val;
}

static void reset_fake(void)
{
    calls_count = 0;
    status_ret = 0;
    settime_ret = 0;
    control_ret = 0;
    memset(fake_core, 0, sizeof(fake_core));
    memset(fake_cnfg, 0, sizeof(fake_cnfg));
    memset(fake_obs, 0, sizeof(fake_obs));
    memset(fake_chn, 0, sizeof(fake_chn));
    memset(sdam, 0, sizeof(sdam));
    last_write_apid = -1;
    readback_stale = 0;
    obs_error = 0;
    chn_error = 0;
    /* A live arbiter: version 7, three mappings, PPID 0x71 at APID 1 (not EE 0)
     * and APID 2 (EE 0); an unrelated PPID at APID 0. */
    fake_core[0] = 7u << 28;
    fake_core[1] = 3;
    fake_core[0x2000 / 4 + 0] = 0x99u << 8;
    fake_core[0x2000 / 4 + 1] = GH_SDAM_PPID << 8;
    fake_core[0x2000 / 4 + 2] = GH_SDAM_PPID << 8;
    fake_cnfg[0] = 0;
    fake_cnfg[1] = 1;
    fake_cnfg[2] = 0;
}

static int checks_failed;

static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        ++checks_failed;
}

static int call_is(unsigned i, int64_t fn, int64_t a1, int64_t a2)
{
    return i < calls_count && calls_fn[i] == fn && calls_a1[i] == a1 && calls_a2[i] == a2;
}

int main(void)
{
    /* 1. the walk prefers the EE 0 APID */
    reset_fake();
    sdam[0x48] = 0x01;
    check(PianoGhFindSdam() == 2, "the SDAM 0x7100 walk prefers the EE 0 APID");

    /* 2. arm: reason = bootloader, then the 0056 sequence */
    check(PianoGhWdtArm() == 1, "arm returns armed when the hypervisor accepts");
    check(sdam[0x48] == 0x05, "arm writes SDAM 0x48 reason 2, bit 0 kept");
    check(last_write_apid == 2, "the reason write uses the EE 0 channel");
    check(call_is(0, (int64_t)GH_WDT_STATUS, 0, 0), "arm reads STATUS first");
    check(call_is(1, (int64_t)GH_WDT_SET_TIME, 30000, 32000),
          "arm sets bark 30000 / bite 32000 (copied from k27 0056)");
    check(call_is(2, (int64_t)GH_WDT_CONTROL, 3, 0), "arm enables with CONTROL 3");
    check(calls_count == 3, "arm issues exactly the three calls");

    /* 3. STATUS refusal: unarmed, reason still set, no further calls */
    reset_fake();
    sdam[0x48] = 0x01;
    status_ret = -5;
    check(PianoGhWdtArm() == 0, "a STATUS refusal leaves the watchdog unarmed");
    check(sdam[0x48] == 0x05, "the reason is still bootloader when the watchdog is unavailable");
    check(calls_count == 1, "a STATUS refusal skips SET_TIME and CONTROL");

    /* 4. SET_TIME refusal */
    reset_fake();
    sdam[0x48] = 0x01;
    settime_ret = 1;
    check(PianoGhWdtArm() == 0, "a SET_TIME refusal leaves the watchdog unarmed");
    check(calls_count == 2, "a SET_TIME refusal skips CONTROL");

    /* 5. ping is one PING call */
    reset_fake();
    PianoGhWdtPing();
    check(call_is(0, (int64_t)GH_WDT_PING, 0, 0), "ping is a single PING call");
    check(calls_count == 1, "ping issues no other call");

    /* 6. disarm: CONTROL 2, reason back to normal (bit 0 kept) */
    reset_fake();
    sdam[0x48] = 0x05;
    PianoGhWdtDisarm();
    check(call_is(0, (int64_t)GH_WDT_CONTROL, 2, 0), "disarm disables with CONTROL 2");
    check(sdam[0x48] == 0x01, "disarm restores the restart reason to normal, bit 0 kept");

    /* 7. a failed raw write is detected; the arm still proceeds */
    reset_fake();
    sdam[0x48] = 0x01;
    obs_error = 1;
    check(PianoGhSetRestartReason(2) == -1, "an observer error is reported as a failed write");
    obs_error = 0;
    sdam[0x48] = 0x01;
    readback_stale = 1;
    check(PianoGhSetRestartReason(2) == -1, "a read-back mismatch is reported as a failed write");
    readback_stale = 0;
    check(PianoGhWdtArm() == 1, "the watchdog still arms when the reason write fails");
    check(calls_count == 3, "the arm sequence runs regardless of the reason write");

    /* 8. a write error (arbiter error bits) is reported */
    reset_fake();
    sdam[0x48] = 0x01;
    chn_error = 1;
    check(PianoGhSetRestartReason(2) == -1, "an owner-channel error is reported");
    check(sdam[0x48] == 0x01, "a failed write leaves the reason byte alone");

    /* 9. merged boot args decide the XNU handoff */
    check(PianoGhWdtArgsHold(NULL, "piano-boot-guard") == 0, "NULL args hold nothing");
    check(PianoGhWdtArgsHold("", "piano-boot-guard") == 0, "empty args hold nothing");
    check(PianoGhWdtArgsHold("quiet debug", "piano-boot-guard") == 0, "unrelated args hold nothing");
    check(PianoGhWdtArgsHold("piano-boot-guard=60 quiet", "piano-boot-guard") == 1,
          "piano-boot-guard is found");
    check(PianoGhWdtArgsHold("piano-reset-after=600", "piano-reset-after") == 1,
          "piano-reset-after is found");
    check(PianoGhWdtXnuTakesOver("quiet") == 0, "plain XNU args do not take over the watchdog");
    check(PianoGhWdtXnuTakesOver("piano-boot-guard=60") == 1, "the guard arg takes over");
    check(PianoGhWdtXnuTakesOver("piano-reset-after=600 piano-sleep=1") == 1,
          "reset-after takes over");

    /* 10. the DarwinBoot decision: armed only across the jump with a guard arg */
    reset_fake();
    sdam[0x48] = 0x05;
    if (PianoGhWdtXnuTakesOver("piano-boot-guard=180"))
        PianoGhWdtPing();
    check(sdam[0x48] == 0x05, "the XNU path with a guard arg keeps reason = bootloader");
    check(call_is(0, (int64_t)GH_WDT_PING, 0, 0) && calls_count == 1,
          "the XNU path with a guard arg stays armed (no CONTROL 2)");
    reset_fake();
    sdam[0x48] = 0x05;
    if (!PianoGhWdtXnuTakesOver("quiet console"))
        PianoGhWdtDisarm();
    check(sdam[0x48] == 0x01, "the XNU path without a guard arg restores the reason");
    check(call_is(0, (int64_t)GH_WDT_CONTROL, 2, 0), "the XNU path without a guard arg disarms");

    printf("%s: fake-HVC/fake-SPMI guard harness, %d failures\n",
           checks_failed ? "FAIL" : "PASS", checks_failed);
    return checks_failed ? 1 : 0;
}
