// SPDX-License-Identifier: GPL-2.0-or-later
// Real suspend reader, fake observer bus. See wake_host.py.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "piano_pm_policy.h"
#include "piano_sleep_sched_policy.h"

static uint32_t hall[4], keyboard[4], *piano_hall = hall, *piano_kbd_status = keyboard;
static int piano_pon_apid = 1, piano_typec_apid = 2;
int piano_usbin_apid = 3;
static uint32_t piano_sleep_wake = 23;
#define PIANO_PON_RT_STS 16
static int error, unstable, rtReads;
static uint8_t cc, rp, plug, key;
static int piano_spmi_read(int id, uint8_t reg, uint8_t *out, unsigned n)
{
    if (error == id) return -1;
    memset(out, 0, n);
    if (id == 1 && reg == 16) *out = key;
    else if (id == 2 && reg == 11) *out = cc;
    else if (id == 2 && reg == 6 && n == 6) { out[0] = rp; out[5] = cc; }
    else if (id == 3 && reg == 16) {
        *out = plug;
        if (unstable && ++rtReads == 2) *out ^= 16;
    } else assert(false);
    return 0;
}
#include "poll.inc"

// Sweep a phase relative to the last completed observation. Only the
// sampling times are synthetic. Use the actual level and arm/check logic.
static unsigned caught(uint32_t mask, unsigned step, unsigned width)
{
    unsigned detected = 0;
    for (unsigned delay = 1; delay <= step; ++delay) {
        struct piano_pm_wake b;
        piano_sleep_wake = mask;
        cc = rp = plug = 0;
        piano_wake_baseline(&b);
        cc = 1;
        rp = 4;
        plug = delay + width > step ? 0x10 : 0;
        detected += observe(&b, step) == PIANO_PM_WAKE_USB;
    }
    return detected;
}

int main(void)
{
    struct piano_pm_wake b;
    struct piano_sched schedule = {0};
    hall[1] = 1;
    keyboard[2] = 16;
    piano_wake_baseline(&b);
    cc = 1;
    assert(!observe(&b, 100)); // attach only
    plug = 17;
    assert(!observe(&b, 200)); // not a consumer
    rp = 4;
    error = 2;
    assert(!observe(&b, 300));
    error = 0;
    unstable = 1;
    assert(!observe(&b, 400));
    unstable = 0;
    assert(observe(&b, 500) == PIANO_PM_WAKE_USB); // present at one poll only
    assert(piano_sched_woke(&schedule, false, true, PIANO_SCHED_MAINTENANCE) == 0);
    piano_wake_baseline(&b);
    assert(!observe(&b, 600));
    plug = 4;
    error = 3;
    assert(!observe(&b, 700));
    error = 0;
    assert(observe(&b, 800) == PIANO_PM_WAKE_USB); // CC still attached
    key = 128;
    assert(observe(&b, 900) == PIANO_PM_WAKE_POWER_KEY);
    key = 0;
    piano_sleep_wake = 19;
    piano_wake_baseline(&b);
    plug = 17;
    assert(!observe(&b, 1000));
    assert(piano_sched_woke(&schedule, true, true, PIANO_SCHED_MAINTENANCE) == PIANO_SCHED_MAINTENANCE);
    assert(schedule.fired[PIANO_SCHED_MAINTENANCE] == 1);

    hall[1] = 0;
    assert(!observe(&b, 1100) && !observe(&b, 2099));
    hall[1] = 1;
    assert(!observe(&b, 2100) && !observe(&b, 2200));
    hall[1] = 0;
    assert(!observe(&b, 2300) && !observe(&b, 3300));
    hall[1] = 1;
    assert(!observe(&b, 3400) && observe(&b, 3500) == PIANO_PM_WAKE_LID);
    puts("elapsed cover 0186 OK");
    piano_sleep_wake = 23;
    piano_wake_baseline(&b);
    hall[1] = 0;
    keyboard[3] = 1;
    for (unsigned i = 0; i < 4096; ++i)
        assert(!observe(&b, 4000 + i / 8)); // repeated IRQs in the same timer tick
    assert(!b.cover_closed && !(b.src & PIANO_SRC_KEYBOARD));
    hall[1] = UINT32_MAX;
    assert(!observe(&b, 4999));
    hall[1] = 0;
    assert(!observe(&b, 5000) && !observe(&b, 5999) && !b.cover_closed);
    assert(!observe(&b, 6000) && b.cover_closed);
    hall[1] = 1;
    assert(!observe(&b, 6001) && observe(&b, 6002) == PIANO_PM_WAKE_LID);
    keyboard[3] = 0;
    puts("4096 cover IRQ polls, unreadable sample, closed key and reopen OK");
    assert(caught(19, 100, 100) == 0);
    assert(caught(23, 100, 100) == 100);
    assert(caught(23, 100, 30) == 30);
    assert(caught(23, 5000, 100) == 100);
    puts("100 ms pulse: A 0/100, B 100/100, watchdog only 100/5000. 30 ms pulse: B 30/100");
    puts("supply gain/loss, role, unstable, read failures, key, RTC, mask OK");
}
