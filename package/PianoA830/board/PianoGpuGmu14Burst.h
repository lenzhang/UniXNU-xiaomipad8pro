/* SPDX-License-Identifier: MIT */
#ifndef PIANO_GPU_GMU14_BURST_H
#define PIANO_GPU_GMU14_BURST_H
#include <stdint.h>

// Admit one guard round at 1100 MHz per four seconds. Keep 23 C of raw
// headroom below the 95 C ladder entry: S43's fastest logged rise was
// 20.9 C in 708 ms and the individual tick temperatures are unknown.
struct PianoGpuGmu14Burst {
    static constexpr int32_t EntryDeci=720;
    static constexpr uint64_t RefillNs=4000000000ull;
    static constexpr uint64_t MaxGapNs=125000000;

    bool admit(uint64_t now,uint64_t gap,int32_t raw,int32_t filtered16,bool eligible) {
        if(!eligible || !gap || gap>MaxGapNs || raw>EntryDeci || filtered16>EntryDeci*16 || now<refillAt_)return false;
        refillAt_=now+RefillNs;
        return true;
    }

private:
    uint64_t refillAt_=0;
};
#endif
