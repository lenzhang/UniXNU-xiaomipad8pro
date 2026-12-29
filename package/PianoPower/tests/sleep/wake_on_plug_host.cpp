// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real policy and its driver's rate-limit clock. No display or power service.
#include "WakeOnPlug.h"
#include <cassert>
#include <cstdio>
using namespace pianopower;

uint64_t continuous;
uint64_t mach_continuous_time() { return continuous * 1000000; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *out) { *out = t; }
#include "clock.inc"

int main()
{
    WopState state;
    WopInput in{true, kWopEdgePlan, true, false, 1, 1, 0};
    auto observe = [&](uint64_t uptime, uint64_t real) {
        continuous = real;
        in.nowMs = policyClock(uptime);
        return wopDecide(in, &state) != nullptr;
    };
    assert(observe(100, 100));
    in.edge = kWopEdgeSource;
    assert(!observe(101, 101)); // two producers, one request
    in.awake = false;
    assert(!observe(110, 60110)); // true sleep has its own wake source
    in.awake = true;
    in.attachedBeforeSleep = true;
    assert(!observe(110, 60110)); // resume replay
    in.attachedBeforeSleep = false;
    assert(observe(115, 60115)); // real detach and attach, >10s since last
    in.edge = kWopEdgePlan;
    assert(!observe(116, 60116));
    assert(!observe(10114, 70114));
    assert(observe(10115, 70115));
    puts("display: stopped uptime, sleep, replay, replug, two producers and 10s boundary OK");
}
