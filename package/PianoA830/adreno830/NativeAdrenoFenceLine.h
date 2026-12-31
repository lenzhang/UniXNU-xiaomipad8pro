/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_FENCE_LINE_H
#define NATIVE_ADRENO_FENCE_LINE_H
#include "NativeAdrenoFenceSeq.h"
#include <stddef.h>
#include <stdint.h>

/* The fences of the ABI over the rings that finish them. The donor (yzddmr6/onepluspad-2pro-macos, core/GpuTimeline.h and
 * GpuScheduler.cpp) keeps a job's number on its ring apart from the value its client waits for, so a job can go on any ring, and again on
 * another after a recovery. Our client's value is one 32-bit sequence over all connections (NativeAdrenoABI.h), given when a job is
 * admitted; the jobs of different rings pass in any order. One can stay unfinished while the others go once around the 32 bits, so inside
 * the driver a job is its 64-bit sequence, whose low word is the fence; what only has a fence is answered for the last half range.
 *
 * An entry is a fence that was given and is not known to have passed: a job waiting for a ring, or on a ring under that ring's number.
 * Its state is one 64-bit word that stays in its place, so any context reads the table without a lock (the fence interrupt too). Writers
 * hold the submit object's ring lock. */
class NativeAdrenoFenceLine final {
public:
    enum : unsigned {Rings=4,Entries=128};
    /* Where ring's CP writes the number it finished last (memptrs + 4). */
    void bind(unsigned ring,const volatile uint32_t *finished) {finished_[ring]=finished;}

    /* What issue() gives next, for a record that has to be there before the fence is; low word 0 is the ABI's "none". */
    uint64_t nextSequence() const {return uint32_t(issued_+1)?issued_+1:issued_+2;}
    /* The next fence's sequence, waiting for a ring; 0 when more are unfinished than any set of job slots holds. */
    uint64_t issue()
    {
        Entry *free=nullptr;
        for(Entry &entry:entries_) {
            const uint64_t word=entry.word;   /* the writer's own */
            if(word && !finished(word))continue;
            if(word)clear(entry);
            free=&entry;
            break;
        }
        if(!free)return 0;
        const uint64_t next=nextSequence();
        /* The entry before the number: whoever finds the fence issued finds it unfinished. The word is 0 while the sequence changes. */
        __atomic_store_n(&free->sequence,next,__ATOMIC_RELEASE);
        __atomic_store_n(&free->word,pack(next,0,0,Waiting),__ATOMIC_RELEASE);
        __atomic_store_n(&issued_,next,__ATOMIC_RELEASE);
        return next;
    }
    /* On ring under number, before the CP can finish it. */
    void placed(uint64_t sequence,unsigned ring,uint32_t number)
    {
        if(Entry *entry=find(sequence))__atomic_store_n(&entry->word,pack(sequence,number,ring,Placed),__ATOMIC_RELEASE);
    }
    /* The ring was emptied under it. */
    void waiting(uint64_t sequence)
    {
        if(Entry *entry=find(sequence))__atomic_store_n(&entry->word,pack(sequence,0,0,Waiting),__ATOMIC_RELEASE);
    }
    /* It passed, or never will: its waiters go on. */
    void done(uint64_t sequence) {if(Entry *entry=find(sequence))clear(*entry);}
    /* Before a ring's numbers are written anew: what passed stays passed. */
    void settle() {for(Entry &entry:entries_)if(entry.word && finished(entry.word))clear(entry);}

    /* Any context. */
    uint64_t issuedSequence() const {return __atomic_load_n(&issued_,__ATOMIC_ACQUIRE);}
    uint32_t lastSubmitted() const {return uint32_t(issuedSequence());}
    bool issuedFence(uint32_t fence) const
    {
        const uint64_t issued=issuedSequence();
        const uint32_t behind=uint32_t(issued)-fence;
        return fence && behind<UINT32_C(1)<<31 && behind<issued;
    }
    /* A fence of the last half range. False, too, while one from an earlier time around the numbers is unfinished. */
    bool passed(uint32_t fence) const {return issuedFence(fence) && !open(fence);}
    /* Whether an unfinished job has this fence, however long ago it was given. */
    bool open(uint32_t fence) const
    {
        for(const Entry &entry:entries_) {
            const uint64_t word=__atomic_load_n(&entry.word,__ATOMIC_ACQUIRE);
            if(word && uint32_t(word>>32)==fence && !over(entry,word))return true;
        }
        return false;
    }
    /* That one job. */
    bool passedAt(uint64_t sequence) const
    {
        if(!sequence || sequence>issuedSequence())return false;
        for(const Entry &entry:entries_) {
            uint64_t word,at;
            if(read(entry,&word,&at) && at==sequence)return over(entry,word);
        }
        return true;
    }
    /* The newest fence with everything up to it passed. */
    uint64_t passedSequence() const {return low(UINT64_MAX);}
    /* The same for who has no more than 32 bits to compare: a job half the range behind is no neighbour of the fences they ask for. */
    uint32_t lowWater() const {return uint32_t(low(UINT64_C(1)<<31));}
    /* A fence as far as a quarter of the range behind the newest is unfinished: 32 bits do not tell the old ones from the new. */
    bool stretched() const
    {
        constexpr uint64_t Far=UINT64_C(1)<<30;
        if(issuedSequence()<Far)return false;
        const uint64_t passed=passedSequence();
        return issuedSequence()-passed>=Far;
    }
    /* The newest fence that passed, whatever is unfinished before it. One look at the table: this runs in the fence interrupt. */
    uint32_t newestPassed() const
    {
        const uint64_t issued=issuedSequence();
        uint64_t open[Entries/64]={};
        eachOpen(issued,[&](uint64_t sequence) {
            const uint64_t behind=issued-sequence;
            if(behind<Entries)open[behind/64]|=UINT64_C(1)<<behind%64;
        });
        for(uint32_t behind=0;behind<Entries && behind<issued;++behind)
            if(!(open[behind/64]>>behind%64&1) && uint32_t(issued)!=behind)return uint32_t(issued)-behind;   /* 0 is no fence */
        return lowWater();
    }
    /* Grows with every fence that passes, in whatever order. */
    uint32_t passedCount() const
    {
        const uint64_t issued=issuedSequence();
        uint32_t open=0;
        eachOpen(issued,[&](uint64_t) {++open;});
        return uint32_t(issued)-open;
    }
    /* Each issued sequence that has not passed, in no order. */
    template<class F> void eachUnfinished(F f) const {eachOpen(issuedSequence(),f);}
    /* Where its job is: false when it passed or still waits for a ring. */
    bool on(uint32_t fence,unsigned *ring,uint32_t *number) const
    {
        for(const Entry &entry:entries_) {
            const uint64_t word=__atomic_load_n(&entry.word,__ATOMIC_ACQUIRE);
            if(!word || uint32_t(word>>32)!=fence)continue;
            if((word&3)!=Placed || over(entry,word))return false;
            *ring=unsigned(word>>2)&3;*number=uint32_t(word>>4)&NumberMask;
            return true;
        }
        return false;
    }
#ifdef ADRENO830_HOST_TEST
    void seed(uint64_t issued) {for(Entry &entry:entries_)entry={};issued_=issued;}
    /* The others gave and finished so many in the meantime. */
    void skip(uint64_t issued) {issued_=issued;}
#endif

private:
    /* fence << 32 | the low 28 bits of the ring's number << 4 | ring << 2 | state; 0: free */
    enum : uint32_t {Waiting=1,Placed=2,NumberMask=0x0fffffff};
    struct Entry {uint64_t word,sequence;};
    const volatile uint32_t *finished_[Rings]={};
    Entry entries_[Entries]={};
    uint64_t issued_=0;   /* low word: the newest fence; high word: how often the numbers began anew */
    static constexpr uint64_t pack(uint64_t sequence,uint32_t number,unsigned ring,uint32_t state)
    {
        return sequence<<32|uint64_t(number&NumberMask)<<4|ring<<2|state;
    }
    static void clear(Entry &entry) {__atomic_store_n(&entry.word,uint64_t(0),__ATOMIC_RELEASE);}
    Entry *find(uint64_t sequence)
    {
        for(Entry &entry:entries_)if(entry.word && entry.sequence==sequence)return &entry;
        return nullptr;
    }
    /* What an entry says and of which job; false when it is free. */
    static bool read(const Entry &entry,uint64_t *word,uint64_t *sequence)
    {
        for(;;) {
            if(!(*word=__atomic_load_n(&entry.word,__ATOMIC_ACQUIRE)))return false;
            *sequence=__atomic_load_n(&entry.sequence,__ATOMIC_ACQUIRE);
            if(__atomic_load_n(&entry.word,__ATOMIC_ACQUIRE)==*word)return true;
        }
    }
    /* The unfinished ones up to issued; the rest were given since. */
    template<class F> void eachOpen(uint64_t issued,F f) const
    {
        for(const Entry &entry:entries_) {
            uint64_t word,sequence;
            if(read(entry,&word,&sequence) && sequence<=issued && !over(entry,word))f(sequence);
        }
    }
    /* The newest with everything before it passed, but for what is as far behind as that. */
    uint64_t low(uint64_t far) const
    {
        const uint64_t issued=issuedSequence();   /* first: what is given from here on is newer than the answer */
        uint64_t result=issued;
        eachOpen(issued,[&](uint64_t sequence) {
            if(issued-sequence>=far)return;
            uint64_t before=sequence-1;
            if(before && !uint32_t(before))--before;
            if(before<result)result=before;
        });
        return result;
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
    bool over(const Entry &entry,uint64_t word) const
    {
        for(;;) {
            if(!finished(word))return false;
            const uint64_t now=__atomic_load_n(&entry.word,__ATOMIC_ACQUIRE);
            if(now==word || now>>32!=word>>32)return true;
            word=now;
        }
    }
};
static_assert(NativeAdrenoFenceLine::Rings==4,"two bits name a ring");
#endif
