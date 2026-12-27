/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stdint.h>
#include <assert.h>
#include <stdio.h>
typedef unsigned EFI_STATUS, BOOLEAN, UINTN;
typedef uint64_t UINT64;
typedef unsigned EFI_INPUT_KEY;
enum {FALSE, TRUE, EFI_SUCCESS = 0};
static UINT64 now;
static unsigned pings, stalls, held, press;
static int UniXNUPogoFailed(void) { return 0; }
static UINT64 GetPerformanceCounter(void) { return now; }
static UINT64 GetTimeInNanoSecond(UINT64 t) { return t; }
static void PianoGhWdtPing(void) { ++pings; }
static EFI_STATUS stall(UINTN us)
{
    assert(++stalls == pings && us == 10000);
    now += (UINT64)us * 1000;
    return 0;
}
static struct services { EFI_STATUS (*Stall)(UINTN); } bs = {stall}, *gBS = &bs;
static BOOLEAN UniXNUToolsPollKey(EFI_INPUT_KEY *k, BOOLEAN *p)
{
    (void)p;
    *k = 13;
    return held || stalls == press;
}
#include "../PianoWait.h"
int main(void)
{
    unsigned k;
    press = 99999;
    assert(!PianoWaitKey(&k, NULL, 15, 0) && pings == 1500);
    held = 1;
    assert(!PianoWaitKey(&k, NULL, 15, 1) && pings == 3000);
    held = 0;
    press = 3060;
    assert(PianoWaitKey(&k, NULL, 15, 1) && pings == 3060);
    puts("absent, repeating and fresh confirmation: ok");
}
