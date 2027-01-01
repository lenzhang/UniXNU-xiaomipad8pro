// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027 UniXNU-piano contributors
// ml_delay_should_spin() of k27 0232, from the patched file (delay.h): the timebase is the 19.2 MHz of the tablet.
#include <stdint.h>
#include <stdio.h>
typedef int boolean_t;
#define TRUE 1
#define FALSE 0
#define NSEC_PER_USEC 1000ull
#define __improbable(x) (x)
typedef struct { uint64_t cpu_idle_latency; } cpu_data_t;
static cpu_data_t cpu;
static int known;
static cpu_data_t *getCpuDatap(void) { return &cpu; }
static void clock_interval_to_absolutetime_interval(uint32_t n, uint64_t scale, uint64_t *out) { *out = known ? n * scale * 192 / 10000 : 0; }
#include "delay.h"
int main(void)
{
    const uint64_t us = 1000 * 192 / 10000;
    int bad = ml_delay_should_spin(us);                                            // before the timebase is known: block
    known = 1;
    bad |= !ml_delay_should_spin(1) << 1 | !ml_delay_should_spin(2 * us) << 2 | !ml_delay_should_spin(192) << 3;
    bad |= ml_delay_should_spin(193) << 4 | ml_delay_should_spin(1000 * us) << 5;
    cpu.cpu_idle_latency = 50;                                                     // a latency that somebody registered goes first
    bad |= !ml_delay_should_spin(49) << 6 | ml_delay_should_spin(50) << 7;
    printf("wrong answers: %#x\n", bad);
    return bad != 0;
}
