// SPDX-License-Identifier: BSD-2-Clause-Patent
// Policy-worker observations. Wall includes suspend, uptime stops.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "session.inc"

int main()
{
    ChargeHistory h;
    h.edge(0, false, true, false); // data-only
    assert(!h.count);
    h.edge(10, true, false, false);
    h.measure(15, 9, 80000, "old");
    h.measure(22, 20, 15000, "PD");
    h.measure(24, 20, 50000, "duplicate");
    h.measure(36, 35, 22000, "PPS pump");
    h.measure(45, 44, 9500, "buck");
    h.edge(50, false, false, false); // codec reset, no physical evidence
    h.resume(7200050);
    h.edge(7200060, true, false, false);
    h.measure(7200061, 49, 70000, "pre-suspend");
    h.measure(7200062, 7200063, 70000, "future");
    h.edge(7200080, false, true, false);
    assert(h.count == 1 && h.last.durationMs == 7200070 && h.last.peakMW == 22000);
    assert(!strcmp(h.last.protocol, "PPS pump") && h.last.samples == 3);
    h.edge(7200081, false, true, false);
    h.edge(7200082, true, false, false);
    assert(h.count == 1 && h.last.peakMW == 22000);
    h.measure(7200084, 7200083, 0, "USB");
    h.edge(7200085, true, false, true); // new committed sink with no intervening decision
    assert(h.count == 2 && h.last.samples == 1 && !h.last.peakMW && h.last.durationMs == 3);
    h.measure(7300085, 7200086, 99999, "stale");
    h.edge(7300086, false, true, false);
    assert(h.count == 3 && !h.last.samples && !h.last.peakMW);
    h.edge(7300090, true, false, false);
    h.measure(7300095, 7300094, -4000, "USB");
    h.edge(7300100, false, true, false);
    assert(h.count == 4 && h.last.samples == 1 && !h.last.peakMW);
    ChargeHistory cc;
    cc.observe(10, true, false, 1);
    cc.connector(true, true);
    cc.observe(20, true, false, 1);
    assert(cc.count == 0); // late confirmation
    cc.connector(false, false);
    cc.connector(true, false);
    cc.observe(30, true, false, 1);
    cc.observe(40, true, false, 1);
    assert(cc.count == 1 && cc.last.durationMs == 20);
    cc.observe(50, true, false, 2);
    assert(cc.count == 2 && cc.last.durationMs == 20);
    puts("charge: four closes, stale, PPS-buck, stopped uptime, replug and zero OK");
}
