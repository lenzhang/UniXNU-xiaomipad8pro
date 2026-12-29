/* SPDX-License-Identifier: MIT */
#ifndef SMMU_SPLIT_TRACE_H
#define SMMU_SPLIT_TRACE_H
#include "ArmSmmu4KProgram.h"
#include <cassert>
#include <vector>

/* Observe the CPU slot at every publication and MMIO operation, including the final idle read and barrier.
 * The second transaction, if any, is the live kit's leaf teardown after the split. */
struct SmmuSplitTrace {
    static constexpr size_t cb=0x20000;
    volatile uint64_t *slot;
    uint64_t base;
    enum Phase { Block, Child, Invalid, Invalidate, Sync, Poll, Idle, Complete, Table } phase=Block;
    unsigned pages=0,polls=0;
    bool stuck=false;
    std::vector<uint64_t> after;
    SmmuSplitTrace(volatile uint64_t *entry,uint64_t va):slot(entry),base(va) {assert((*slot&3)==1);}
    void publish(volatile uint64_t *page)
    {
        const bool parent=page==slot-((base>>21)&511);
        if(phase==Block) {assert(!parent && (*slot&3)==1);phase=Child;}
        else if(phase==Child) {assert(parent && !*slot);phase=Invalid;}
        else if(phase==Complete) {assert(parent && (*slot&3)==3);phase=Table;}
        else assert(phase==Table && (*slot&3)==3);
    }
    static int barrier(void *p)
    {
        auto &t=*static_cast<SmmuSplitTrace *>(p);
        if(t.phase==Table)return 0;
        assert(!*t.slot);
        if(t.phase==Invalid)t.phase=Invalidate;
        else if(t.phase==Sync)t.phase=Poll;
        else {assert(t.phase==Idle);t.phase=Complete;}
        return 0;
    }
    static int write64(void *p,size_t offset,uint64_t value)
    {
        auto &t=*static_cast<SmmuSplitTrace *>(p);
        assert(offset==cb+0x600);
        if(t.phase==Table) {t.after.push_back(value);return 0;}
        assert(t.phase==Invalidate && !*t.slot && t.pages<512);
        assert(value==((UINT64_C(1)<<48)|((t.base>>12)+t.pages)));
        ++t.pages;
        return 0;
    }
    static int write32(void *p,size_t offset,uint32_t)
    {
        auto &t=*static_cast<SmmuSplitTrace *>(p);
        assert(offset==cb+0x7f0);
        if(t.phase==Table)return 0;
        assert(t.phase==Invalidate && !*t.slot && t.pages==512);
        t.phase=Sync;
        return 0;
    }
    static int read32(void *p,size_t offset,uint32_t *value)
    {
        auto &t=*static_cast<SmmuSplitTrace *>(p);
        assert(offset==cb+0x7f4);
        if(t.phase==Table) {*value=0;return 0;}
        assert(t.phase==Poll && !*t.slot);
        *value=++t.polls==1 || t.stuck;
        if(!*value)t.phase=Idle;
        return 0;
    }
    ArmSmmu4KIo io{this,cb+4096,read32,nullptr,write32,write64,barrier};
};
#endif
