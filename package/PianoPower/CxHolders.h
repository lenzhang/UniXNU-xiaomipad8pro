// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Who kept CX up in a system sleep, as the always-on processor saw it: its low-power monitor ("lpm_mon") writes one line per period into
// its message RAM while the tablet sleeps, one byte for each processor and power client of the SoC, non-zero for one that holds CX.
// Our own sleep votes say only what we ask for; this says who else does.
//
// The stock kernel has the same picture in debugfs and turns the monitor on after a sleep without CX collapse. Messages, layout and the
// order of the names on SM8750: facts from Xiaomi's GPL kernel drivers/soc/qcom/sys_pm_vx.c and from this tablet's stock device tree
// (qcom,sys-pm-sun, 0x0c320000). No code is taken from it.
//
//   word 0: 0xcc (CX), 0xaa (AOSS) or 0xdd (DDR) in bits 7:0; lines the log can hold, bits 15:8
//   word 1: period in ms, bits 15:0; shift of the time stamps, 23:16; lines the AOP gathers before it writes them here, 31:24
//   a line: its time stamp >> shift (0: the log ends here), then a byte per client, 4 to a word. All 0: CX went off.
// Portable; host test: tests/cx_holders_host.cpp.
#pragma once
#include <stdint.h>

namespace cxholders {

constexpr uint64_t kBase = 0x0c320000;
constexpr uint32_t kBytes = 0x400;
constexpr const char *kStart = "{class: lpm_mon, type: cxpc, dur: 1000, flush: 5, ts_adj: 1}";
constexpr const char *kStop = "{class: lpm_mon, type: cxpc, dur: 1000, flush: 1, log_once: 1}";

constexpr const char *kClients[] = {
    "tz", "l3", "apps", "hyp", "secproc", "adsp", "adsp-cesta", "aop", "debug", "gpu", "display", "cdsp", "tme-hw", "tme-sw",
    "modem-sw", "modem-hw", "modem-cesta", "wlan-rf", "wlan-bb", "camera-cesta", "camera1", "camera2", "pcie0-cesta", "mm-cesta",
    "ddr-aux", "arc-cprf"};
constexpr unsigned kCount = sizeof kClients / sizeof kClients[0];
constexpr unsigned kLineWords = 1 + (kCount + 3) / 4, kLinesMax = (kBytes / 4 - 2) / kLineWords;

struct Seen {
    uint32_t head[2];
    unsigned lines, off;              // lines read; those in which nobody held CX
    uint64_t first, last;             // time stamps, AOP ticks
    unsigned held[kCount];            // the lines in which this client held it
    uint8_t low[kCount], high[kCount];  // its byte over those lines
};

// False: no CX log there (the monitor never ran).
inline bool decode(const uint32_t (&words)[kBytes / 4], Seen &seen)
{
    seen = {};
    seen.head[0] = words[0];
    seen.head[1] = words[1];
    if ((words[0] & 0xff) != 0xcc) return false;
    const unsigned shift = words[1] >> 16 & 0xff, holds = words[0] >> 8 & 0xff, lines = holds < kLinesMax ? holds : kLinesMax;
    for (; seen.lines < lines; ++seen.lines) {
        const uint32_t *line = words + 2 + seen.lines * kLineWords;
        if (!line[0]) break;
        seen.last = uint64_t(line[0]) << (shift < 32 ? shift : 0);
        if (!seen.lines) seen.first = seen.last;
        bool held = false;
        for (unsigned i = 0; i < kCount; ++i) {
            const uint8_t v = uint8_t(line[1 + i / 4] >> 8 * (i % 4));
            if (!v) continue;
            held = true;
            if (!seen.held[i]++ || v < seen.low[i]) seen.low[i] = v;
            if (v > seen.high[i]) seen.high[i] = v;
        }
        seen.off += !held;
    }
    return true;
}

// " apps 31 adsp 4": everyone who held CX in some line, with the number of lines.
template <class Text> void holders(Text &t, const Seen &seen)
{
    bool any = false;
    for (unsigned i = 0; i < kCount; ++i)
        if (seen.held[i]) {
            t.add(" %s %u", kClients[i], seen.held[i]);
            any = true;
        }
    if (!any) t.add(" nobody");
}

}  // namespace cxholders
