/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_FENCE_LINE_H
#define NATIVE_ADRENO_FENCE_LINE_H
#include "NativeAdrenoFenceSeq.h"
#include <stddef.h>
#include <stdint.h>

/* The fences of the ABI over the rings that finish them. The donor (yzddmr6/onepluspad-2pro-macos, core/GpuTimeline.h and
 * GpuScheduler.cpp) keeps a job's number on its ring apart from the value its client waits for, so a job can go on any ring, and again on
 * another after a recovery. Our client's value is one 32-bit sequence over all connections (NativeAdrenoABI.h), given when a job is
 * admitted; the jobs of different rings pass in any order.
 *
 * An entry is a fence that was given and is not known to have passed: a job waiting for a ring, or on a ring under that ring's number.
 * It is one 64-bit word that stays in its place, so any context reads the table without a lock (the fence interrupt too). Writers hold
 * the submit object's ring lock. */
class NativeAdrenoFenceLine final {
public:
    enum : unsigned {Rings=4,Entries=128};
    /* Where ring's CP writes the number it finished last (memptrs + 4). */
    void bind(unsigned ring,const volatile uint32_t *finished) {finished_[ring]=finished;}

    /* What issue() gives next, for a record that has to be there before the fence is; low word 0 is the ABI's "none". */
    uint64_t nextSequence() const {return uint32_t(issued_+1)?issued_+1:issued_+2;}
    /* The next fence, waiting for a ring; 0 when more are unfinished than any set of job slots holds. */
    uint32_t issue()
    {
        uint64_t *free=nullptr;
        for(uint64_t &entry:entries_) {
            const uint64_t word=entry;   /* the writer's own */
            if(word && !finished(word))continue;
            if(word)clear(entry);
            free=&entry;
            break;
        }
        if(!free)return 0;
        const uint64_t next=nextSequence();
        /* The entry before the number: whoever finds the fence issued finds it unfinished. */
        __atomic_store_n(free,pack(uint32_t(next),0,0,Waiting),__ATOMIC_RELEASE);
        __atomic_store_n(&issued_,next,__ATOMIC_RELEASE);
        return uint32_t(next);
    }
    /* On ring under number, before the CP can finish it. */
    void placed(uint32_t fence,unsigned ring,uint32_t number)
    {
        if(uint64_t *entry=find(fence))__atomic_store_n(entry,pack(fence,number,ring,Placed),__ATOMIC_RELEASE);
    }
    /* The ring was emptied under it. */
    void waiting(uint32_t fence)
    {
        if(uint64_t *entry=find(fence))__atomic_store_n(entry,pack(fence,0,0,Waiting),__ATOMIC_RELEASE);
    }
    /* It passed, or never will: its waiters go on. */
    void done(uint32_t fence) {if(uint64_t *entry=find(fence))clear(*entry);}
    /* Before a ring's numbers are written anew: what passed stays passed. */
    void settle() {for(uint64_t &entry:entries_)if(entry && finished(entry))clear(entry);}

    /* Any context. */
    uint64_t issuedSequence() const {return __atomic_load_n(&issued_,__ATOMIC_ACQUIRE);}
    uint32_t lastSubmitted() const {return uint32_t(issuedSequence());}
    bool issuedFence(uint32_t fence) const
    {
        const uint64_t issued=issuedSequence();
        const uint32_t behind=uint32_t(issued)-fence;
        return fence && behind<UINT32_C(1)<<31 && behind<issued;
    }
    bool passed(uint32_t fence) const
    {
        if(!issuedFence(fence))return false;
        for(const uint64_t &entry:entries_) {
            const uint64_t word=__atomic_load_n(&entry,__ATOMIC_ACQUIRE);
            if(word && uint32_t(word>>32)==fence)return over(entry,word);
        }
        return true;
    }
    /* The newest fence with everything up to it passed, as a 64-bit sequence and as the fence. */
    uint64_t passedSequence() const
    {
        const uint64_t issued=issuedSequence();   /* first: what is given from here on is newer than the answer */
        uint64_t low=issued;
        for(const uint64_t &entry:entries_) {
            const uint64_t word=__atomic_load_n(&entry,__ATOMIC_ACQUIRE);
            if(!word || over(entry,word))continue;
            const uint32_t behind=uint32_t(issued)-uint32_t(word>>32);
            if(behind>=UINT32_C(1)<<31)continue;   /* given since */
            uint64_t before=issued-behind-1;
            if(before && !uint32_t(before))--before;
            if(before<low)low=before;
        }
        return low;
    }
    uint32_t lowWater() const {return uint32_t(passedSequence());}
    /* Grows with every fence that passes, in whatever order. */
    uint32_t passedCount() const
    {
        const uint64_t issued=issuedSequence();
        uint32_t open=0;
        for(const uint64_t &entry:entries_) {
            const uint64_t word=__atomic_load_n(&entry,__ATOMIC_ACQUIRE);
            open+=word && uint32_t(issued)-uint32_t(word>>32)<UINT32_C(1)<<31 && !over(entry,word);
        }
        return uint32_t(issued)-open;
    }
    /* Where its job is: false when it passed or still waits for a ring. */
    bool on(uint32_t fence,unsigned *ring,uint32_t *number) const
    {
        for(const uint64_t &entry:entries_) {
            const uint64_t word=__atomic_load_n(&entry,__ATOMIC_ACQUIRE);
            if(!word || uint32_t(word>>32)!=fence)continue;
            if((word&3)!=Placed || over(entry,word))return false;
            *ring=unsigned(word>>2)&3;*number=uint32_t(word>>4)&NumberMask;
            return true;
        }
        return false;
    }
#ifdef ADRENO830_HOST_TEST
    void seed(uint64_t issued) {for(uint64_t &entry:entries_)entry=0;issued_=issued;}
#endif

private:
    /* fence << 32 | the low 28 bits of the ring's number << 4 | ring << 2 | state; 0: free */
    enum : uint32_t {Waiting=1,Placed=2,NumberMask=0x0fffffff};
    const volatile uint32_t *finished_[Rings]={};
    uint64_t entries_[Entries]={};
    uint64_t issued_=0;   /* low word: the newest fence; high word: how often the numbers began anew */
    static constexpr uint64_t pack(uint32_t fence,uint32_t number,unsigned ring,uint32_t state)
    {
        return uint64_t(fence)<<32|uint64_t(number&NumberMask)<<4|ring<<2|state;
    }
    static void clear(uint64_t &entry) {__atomic_store_n(&entry,uint64_t(0),__ATOMIC_RELEASE);}
    uint64_t *find(uint32_t fence)
    {
        for(uint64_t &entry:entries_)if(entry && uint32_t(entry>>32)==fence)return &entry;
        return nullptr;
    }
    /* Far fewer than half of 2^28 are ever on a ring. The acquire orders what the job wrote before what the reader does next. */
    bool finished(uint64_t word) const
    {
        if((word&3)!=Placed)return false;
        const volatile uint32_t *at=finished_[(word>>2)&3];
        const uint32_t now=__atomic_load_n(const_cast<const uint32_t *>(at),__ATOMIC_ACQUIRE);
        return ((now-uint32_t(word>>4))&NumberMask)<(NumberMask+1)/2;
    }
    /* The same for a reader, whom a recovery can overtake: it sends the job back to wait before it writes the ring's number anew, so a
     * number read after that finds another word here. */
    bool over(const uint64_t &entry,uint64_t word) const
    {
        for(;;) {
            if(!finished(word))return false;
            const uint64_t now=__atomic_load_n(&entry,__ATOMIC_ACQUIRE);
            if(now==word || now>>32!=word>>32)return true;
            word=now;
        }
    }
};
static_assert(NativeAdrenoFenceLine::Rings==4,"two bits name a ring");
#endif
