/* SPDX-License-Identifier: MIT */
#ifndef A830_CP_TIMING_H
#define A830_CP_TIMING_H
#include "AdrenoPM4.h"
#include <stddef.h>
#include <stdint.h>

/* Per-submit CP-side timing (UniXNU-piano, 2026-12-13, REA-a830-submit-timing-1213 "Fix-image gate").
 *
 * What it measures: the ~25 ms each render-server submission is "busy" (machdep.piano_gpu_busy) is one span today. Three
 * CP_ALWAYS_ON_COUNTER stamps inside a framed submission's own framing split it; no wait, thread switch or fence is added and
 * every packet the framing had keeps its thread and its order:
 *   start  after the prologue's CP_WAIT_FOR_IDLE, before the threads and IFPC are set: the CP reached this submission (BR);
 *   end    after the user words, at the framed fence's BR selection, before the CCU invalidates: the user words are issued;
 *   done   after the BR wait on the BV fence (the full-surface CACHE_CLEAN writeback), before the ring timestamp.
 * CP_REG_TO_MEM stores the counter pair as one 64-bit value and waits for the microengine, not for the shaders, so "end" is
 * issue progress (Mesa tu_query_pool.cc). The packet is the direct profiler's (tooling/metal/direct-a830/GpuTiming.cpp): Mesa
 * cecc0e96d adreno_pm4.xml CP_REG_TO_MEM, REG 0..17, CNT 18..29, 64B bit 30. A last packet, CP_MEM_WRITE (the S8 self-test's),
 * puts the seqno into the slot: a CPU that reads the tag sees the three stamps, and all of it stands before the framed fence's
 * CACHE_CLEAN|IRQ, so a CPU that sees the fence sees the tag.
 * The slots: 64 x 32 bytes at seqno & 63 in the kernel scratch page (GpuScratchIova + OffsetInScratch: above the S8 self-test's
 * 0x300 bytes; privileged read/write, the CPU view write-combined). The queue meter's accountant reads one after the fence
 * acquire (A830Fence); nothing of this is on the submit path but the packets.
 * The spans, in microseconds: submit-to-start = the host's stamp (before the WPTR write) to "start"; cp-exec = start -> end;
 * fence-drain = end -> done; signal = done -> the interrupt or the poll that noticed the fence (only the newest seqno of an
 * accounting pass: the others were seen late by construction). The relation's offset is the quickest notice seen, so
 * submit-to-start carries that latency and signal is what a notice took beyond it: cp-exec and fence-drain are counter against
 * counter (exact), the other two are exact only in their sum.
 * Counter and mach time: the counter is 19.2 MHz with 48 significant bits (it wraps mod 2^48). Mach time is this boot's scaled
 * timebase, 24 MHz on installed k27 (baseline 0042 scales by 5/4), so a stamp becomes
 * mach units through the reduced ratio of mach ticks per second to 19.2 MHz. The relation mach = counter + offset is checked
 * on every completion: (now - done) is that offset plus the latency of the notice, so the smallest one seen is kept, and one
 * further than the slack (2 ms) from it is decided by the next completion: back on the relation, it was a slow notice; away
 * again, the counter stopped or was reset (a jump). The completion that found the relation changed is recorded with whichever
 * the next one makes it.
 * machdep.piano_gpu_cp_timing prints mean, p50, p95 and max of each span over the last WindowSamples recorded submissions; a
 * write starts the window and the counters over (the relation stays). */

namespace a830cptiming {

enum : uint32_t {
    Slots=64,SlotWords=8,SlotBytes=SlotWords*4,RingBytes=Slots*SlotBytes,   /* one slot per seqno & 63 */
    StartWord=0,EndWord=2,DoneWord=4,TagWord=6,                            /* the slot's words: three 64-bit stamps, the tag, a pad */
    OffsetInScratch=0x800,                                                 /* in the kernel scratch page (GpuScratchIova) */
    Pm4RegToMem=0x3e,Pm4MemWrite=0x3d,CounterReg=0x8e7,                    /* CP_REG_TO_MEM, CP_MEM_WRITE, CP_ALWAYS_ON_COUNTER */
    StampWords=4,TagWords=4,                                               /* one stamp packet; the tag packet */
    PrologueWords=StampWords,FenceWords=2*StampWords+TagWords,             /* what a timed framed submission adds to each */
    SubmitWords=PrologueWords+FenceWords,
    WindowSamples=256,CounterHz=19200000,StampBits=40,LimitSeconds=10,TextBytes=768
};
constexpr uint64_t kCounterMask=(uint64_t(1)<<48)-1;
constexpr uint32_t kNone=UINT32_MAX;   /* a span a sample does not know */

/* CP_REG_TO_MEM of the counter pair 0x8E7/0x8E8 as one 64-bit store to the 8-byte aligned iova. Returns the next free index of
 * out, 0 when the packet does not fit. */
inline size_t Stamp(uint32_t *out,size_t capacity,size_t at,uint64_t iova)
{
    uint32_t header=0;
    if(!out || (iova&7) || at>capacity || capacity-at<StampWords)return 0;
    if(AdrenoPM4Type7(Pm4RegToMem,3,&header)!=AdrenoPM4Success)return 0;
    out[at]=header;out[at+1]=CounterReg|(2u<<18)|(1u<<30);
    out[at+2]=uint32_t(iova);out[at+3]=uint32_t(iova>>32);
    return at+StampWords;
}
/* CP_MEM_WRITE of the seqno to the slot's tag: the last packet of a timed submission. */
inline size_t Tag(uint32_t *out,size_t capacity,size_t at,uint64_t iova,uint32_t seqno)
{
    uint32_t header=0;
    if(!out || (iova&3) || at>capacity || capacity-at<TagWords)return 0;
    if(AdrenoPM4Type7(Pm4MemWrite,3,&header)!=AdrenoPM4Success)return 0;
    out[at]=header;out[at+1]=uint32_t(iova);out[at+2]=uint32_t(iova>>32);out[at+3]=seqno;
    return at+TagWords;
}
inline uint64_t Load64(const volatile uint32_t *words)
{
    return __atomic_load_n(reinterpret_cast<const volatile uint64_t *>(words),__ATOMIC_ACQUIRE)&kCounterMask;
}
/* The three stamps of seq (counter ticks) once the CP wrote its tag; false for anything else the slot holds: an untimed
 * seqno (a kernel submission), one not executed, one still in flight. slots is 8-byte aligned. */
inline bool Read(const volatile uint32_t *slots,uint32_t seq,uint64_t *start,uint64_t *end,uint64_t *done)
{
    if(!slots || !start || !end || !done)return false;
    const volatile uint32_t *slot=slots+SlotWords*(seq&(Slots-1));
    if(__atomic_load_n(slot+TagWord,__ATOMIC_ACQUIRE)!=seq)return false;
    *start=Load64(slot+StartWord);*end=Load64(slot+EndWord);*done=Load64(slot+DoneWord);
    return true;
}
/* UniXNU-piano (2026-12-23, W-097): the GPU time of seq's submission, start -> done in counter ticks (the CP reached it after the
 * previous submission's idle wait, to the end of its full-surface writeback): what a client's accumulatedGPUTime adds per job, as
 * Linux msm retire_submit adds alwayson_end - alwayson_start to the context's drm-engine-gpu. False unless the slot holds seq's
 * stamps in order (start <= end <= done, across the 48-bit wrap) within LimitSeconds. The caller keeps the slot from being
 * rewritten while it reads (NativeAdrenoSubmit: under the Ring lock, fewer than Slots - 1 seqnos issued after seq). */
inline bool Busy(const volatile uint32_t *slots,uint32_t seq,uint64_t *ticks)
{
    uint64_t start=0,end=0,done=0;
    if(!ticks || !Read(slots,seq,&start,&end,&done))return false;
    const uint64_t run=(done-start)&kCounterMask,issue=(end-start)&kCounterMask;
    if(issue>run || run>=uint64_t(CounterHz)*LimitSeconds)return false;
    *ticks=run;
    return true;
}
/* Counter ticks to nanoseconds: 1e9 / 19.2e6 = 625 / 12 exactly (Linux msm: * 10000 / 192). Ticks below 2^48 cannot overflow. */
constexpr uint64_t TicksToNs(uint64_t ticks) {return ticks*625/12;}

/* The counter against mach time. */
class Clock {
    uint32_t num_=1,den_=1;            /* mach ticks per counter tick, reduced (1/1 at 19.2 MHz, 5/4 on the k27 line) */
    uint64_t rate_=CounterHz;          /* mach ticks per second */
    uint64_t period_=uint64_t(1)<<48;  /* the counter's period in mach units */
    uint64_t slack_=CounterHz/500;     /* 2 ms */
    uint64_t offset_=0;                /* mach = counter + offset: the smallest (now - done) since the relation started */
    bool have_=false,suspect_=false;   /* a relation is known; the last completion was away from it */
    uint32_t jumps_=0,slow_=0;
    bool Near(uint64_t a,uint64_t b) const {return (a>b?a-b:b-a)<=slack_;}
public:
    enum class Verdict : uint8_t {On,Away,Moved};
    /* Once, before the first completion: mach ticks per second (a830NsToAbs of one second). */
    void SetRate(uint64_t mach_per_second)
    {
        if(!mach_per_second)return;
        rate_=mach_per_second;
        uint64_t a=mach_per_second,b=CounterHz;
        while(b) {const uint64_t r=a%b;a=b;b=r;}
        num_=uint32_t(mach_per_second/a);den_=uint32_t(CounterHz/a);
        period_=((uint64_t(1)<<48)/den_)*num_+(((uint64_t(1)<<48)%den_)*num_)/den_;
        slack_=rate_/500?rate_/500:1;
    }
    /* A stamp to mach units (ticks below 2^48, num small: the product fits). */
    uint64_t ToMach(uint64_t ticks) const {return num_==den_?ticks&kCounterMask:(ticks&kCounterMask)*num_/den_;}
    /* From one mach time to a later one, forward across the counter's wrap. */
    uint64_t Span(uint64_t from,uint64_t to) const {return to>=from?to-from:to+period_-from;}
    uint64_t Limit() const {return rate_*LimitSeconds;}                       /* the longest span a submission can have */
    uint32_t Us(uint64_t mach) const {return mach>=Limit()?kNone:uint32_t((mach*1000000+rate_/2)/rate_);}
    /* One completion: done (mach units) and when it was noticed. latency receives now - done. On: the relation holds (and is
     * tightened when this notice was quicker). Away: more than the slack from it, the first in turn; the caller keeps that
     * sample until the next completion. Moved: the second in turn, the relation is this one from now (jumps). */
    Verdict Observe(uint64_t done,uint64_t now,uint64_t *latency)
    {
        const uint64_t latency_=Span(done,now);
        if(latency)*latency=latency_;
        if(!have_) {have_=true;offset_=latency_;suspect_=false;return Verdict::On;}
        if(Near(latency_,offset_)) {
            if(latency_<offset_)offset_=latency_;
            if(suspect_)++slow_;   /* the completion before was away and this one is back: its notice was slow, the relation is the same */
            suspect_=false;
            return Verdict::On;
        }
        if(!suspect_) {suspect_=true;return Verdict::Away;}
        offset_=latency_;++jumps_;suspect_=false;
        return Verdict::Moved;
    }
    void ResetCounters() {jumps_=0;slow_=0;}
    uint64_t Offset() const {return offset_;}
    uint32_t Jumps() const {return jumps_;}
    uint32_t Slow() const {return slow_;}
    uint32_t Num() const {return num_;}
    uint32_t Den() const {return den_;}
    uint64_t Period() const {return period_;}
    uint64_t Slack() const {return slack_;}
};

struct Summary {uint32_t n,mean,p50,p95,max;};   /* microseconds; n 0: nothing known */

struct Report {
    uint32_t samples;        /* recorded submissions in the window (at most WindowSamples) */
    uint32_t seen;           /* timed seqnos the accountant looked at since the reset */
    uint32_t untimed,invalid,early,polled,batched,slow,jumps,pending;
    uint32_t num,den;        /* mach ticks per counter tick */
    Summary st,ex,dr,sg;     /* submit-to-start, cp-exec, fence-drain, signal */
};
/* Everything one read of the window needs beside the fence: the report, the sort scratch and the line (about 1.5 KiB: the
 * reader's own record, never a stack frame of the kext). */
struct Reader {Report report{};uint32_t scratch[WindowSamples];char text[TextBytes];};
static_assert(TextBytes>=240+4*100,"the line's room: the window and the four spans at their widest (checked in test_a830cptiming)");

/* The last WindowSamples recorded submissions, each span's mean, p50, p95 and max. Written by the queue meter's accountant
 * (one at a time), read and reset from any other thread: no lock, no allocation. */
class Window {
    Clock clock_;
#ifdef ADRENO830_MACOS
    uint64_t dispatch_offset_=UINT64_MAX;
#endif
    uint32_t samples_[WindowSamples*4]={};   /* st, ex, dr, sg by sample & (WindowSamples - 1) */
    uint64_t head_=0;                        /* recorded since the reset; published after the sample's words */
    uint64_t seen_=0;
    uint32_t untimed_=0,invalid_=0,early_=0,polled_=0,batched_=0;
    struct Raw {
        uint64_t start,end,done,now;   /* mach units */
        uint64_t stamp;                /* the host's stamp: mach time's low StampBits bits */
        bool have_stamp,newest,polled;
    };
    Raw held_{};                            /* the completion found away from the relation, until the next one decides */
    bool holding_=false;
    static constexpr uint64_t kStampMask=(uint64_t(1)<<StampBits)-1;
    /* One submission into the window with the relation in force. False: its notice is no latency of this relation (the counter
     * is not where the relation says) - counted invalid, not a sample. */
    bool Place(const Raw &r)
    {
        /* now - done is the relation's offset plus the latency of the notice: the latency alone is the difference. */
        const uint64_t seen=clock_.Span(r.done,r.now);
        uint64_t latency=0;
        if(r.newest) {
            if(seen+clock_.Slack()>=clock_.Offset())latency=seen>clock_.Offset()?seen-clock_.Offset():0;
            else latency=seen+clock_.Period()-clock_.Offset();   /* the counter wrapped since the relation was set */
        }
        if(latency>=clock_.Limit()) {__atomic_add_fetch(&invalid_,1u,__ATOMIC_RELAXED);return false;}
        uint32_t st=kNone;
        if(r.have_stamp) {
            const uint64_t back=(r.start+clock_.Offset()-r.stamp)&kStampMask;
            if(back>kStampMask>>1)__atomic_add_fetch(&early_,1u,__ATOMIC_RELAXED);   /* placed before its own submit */
            else st=clock_.Us(back);
        }
        const uint64_t head=__atomic_load_n(&head_,__ATOMIC_RELAXED);
        uint32_t *sample=samples_+size_t(head&(WindowSamples-1))*4;
        __atomic_store_n(sample,st,__ATOMIC_RELAXED);
        __atomic_store_n(sample+1,clock_.Us(clock_.Span(r.start,r.end)),__ATOMIC_RELAXED);
        __atomic_store_n(sample+2,clock_.Us(clock_.Span(r.end,r.done)),__ATOMIC_RELAXED);
        __atomic_store_n(sample+3,r.newest?clock_.Us(latency):kNone,__ATOMIC_RELAXED);
        __atomic_store_n(&head_,head+1,__ATOMIC_RELEASE);
        if(r.polled)__atomic_add_fetch(&polled_,1u,__ATOMIC_RELAXED);
        if(!r.newest)__atomic_add_fetch(&batched_,1u,__ATOMIC_RELAXED);
        return true;
    }
    /* No inline (the kext's frames stay under 384 bytes): each of the three keeps its own small frame. */
    __attribute__((noinline)) Summary Summarize(unsigned span,uint64_t head,uint32_t n,uint32_t *scratch) const
    {
        Summary s{};
        if(!scratch)return s;
        uint32_t m=0;
        uint64_t sum=0;
        for(uint64_t i=head-n;i<head;++i) {
            const uint32_t v=__atomic_load_n(samples_+size_t(i&(WindowSamples-1))*4+span,__ATOMIC_RELAXED);
            if(v==kNone)continue;
            scratch[m++]=v;sum+=v;
        }
        if(!m)return s;
        for(uint32_t i=1;i<m;++i) {   /* insertion sort: at most WindowSamples values */
            const uint32_t v=scratch[i];
            uint32_t j=i;
            while(j && scratch[j-1]>v) {scratch[j]=scratch[j-1];--j;}
            scratch[j]=v;
        }
        s.n=m;s.mean=uint32_t((sum+m/2)/m);
        s.p50=scratch[(uint64_t(m)*50+99)/100-1];   /* nearest rank */
        s.p95=scratch[(uint64_t(m)*95+99)/100-1];
        s.max=scratch[m-1];
        return s;
    }
public:
    /* Once, before the first completion: mach ticks per second. */
    void Start(uint64_t mach_per_second) {clock_.SetRate(mach_per_second);}
#ifdef ADRENO830_MACOS
    // Dispatch reads the same clock relation as the sysctl, without
    // taking the queue accountant's lock or sorting its sample window.
    uint32_t DispatchQueueUs(uint64_t start,uint64_t done,uint64_t stamp,uint64_t observed) const
    {
        const uint64_t offset=__atomic_load_n(&dispatch_offset_,__ATOMIC_ACQUIRE);
        if(offset==UINT64_MAX)return kNone;
        const uint64_t done_mach=clock_.ToMach(done);
        const uint64_t service=clock_.Span(clock_.ToMach(start),done_mach);
        const uint64_t finish=(done_mach+offset-stamp)&kStampMask;
        return service<=finish && finish<=((observed-stamp)&kStampMask)?clock_.Us(finish-service):kNone;
    }
    void InvalidateDispatchClock() {__atomic_store_n(&dispatch_offset_,UINT64_MAX,__ATOMIC_RELEASE);}
#endif
    /* A timed seqno without stamps (a kernel submission, one the recovery skipped). */
    void Miss() {__atomic_add_fetch(&untimed_,1u,__ATOMIC_RELAXED);}
    /* One accounted framed seqno: its stamps (counter ticks), when its fence was noticed (mach time), the host's stamp for it
     * (the queue meter's, have_stamp false without one), newest: the newest seqno of the accounting pass (only then is now -
     * done the latency of a notice), polled: noticed without the fence interrupt. */
    void Add(uint64_t start,uint64_t end,uint64_t done,uint64_t now,bool have_stamp,uint64_t stamp,bool newest,bool polled)
    {
        __atomic_add_fetch(&seen_,uint64_t(1),__ATOMIC_RELAXED);
        Raw r{};
        r.start=clock_.ToMach(start);r.end=clock_.ToMach(end);r.done=clock_.ToMach(done);r.now=now;
        r.stamp=stamp;r.have_stamp=have_stamp;r.newest=newest;r.polled=polled;
        const uint64_t limit=clock_.Limit();
        if(clock_.Span(r.start,r.end)>=limit || clock_.Span(r.end,r.done)>=limit) {
            __atomic_add_fetch(&invalid_,1u,__ATOMIC_RELAXED);   /* a counter that stopped or wrapped inside the submission */
            return;
        }
        const Clock::Verdict verdict=clock_.Observe(r.done,now,nullptr);
#ifdef ADRENO830_MACOS
        __atomic_store_n(&dispatch_offset_,verdict==Clock::Verdict::Away?UINT64_MAX:clock_.Offset(),__ATOMIC_RELEASE);
#endif
        /* The completion held before this one takes the relation this one leaves in force. */
        if(__atomic_exchange_n(&holding_,false,__ATOMIC_ACQ_REL))Place(held_);
        if(verdict==Clock::Verdict::Away) {   /* away from the relation: the next completion decides which one places it */
            held_=r;
            __atomic_store_n(&holding_,true,__ATOMIC_RELEASE);
            return;
        }
        Place(r);
    }
    /* The window and the counters start over; the relation stays. Any thread. */
    void Reset()
    {
        __atomic_store_n(&holding_,false,__ATOMIC_RELEASE);
        __atomic_store_n(&head_,uint64_t(0),__ATOMIC_RELEASE);
        __atomic_store_n(&seen_,uint64_t(0),__ATOMIC_RELAXED);
        __atomic_store_n(&untimed_,0u,__ATOMIC_RELAXED);
        __atomic_store_n(&invalid_,0u,__ATOMIC_RELAXED);
        __atomic_store_n(&early_,0u,__ATOMIC_RELAXED);
        __atomic_store_n(&polled_,0u,__ATOMIC_RELAXED);
        __atomic_store_n(&batched_,0u,__ATOMIC_RELAXED);
        clock_.ResetCounters();
    }
    /* scratch: WindowSamples words of the reader's. */
    __attribute__((noinline)) Report Make(uint32_t *scratch)
    {
        Report r{};
        const uint64_t head=__atomic_load_n(&head_,__ATOMIC_ACQUIRE);
        const uint32_t n=head<WindowSamples?uint32_t(head):WindowSamples;
        r.samples=n;
        r.seen=uint32_t(__atomic_load_n(&seen_,__ATOMIC_RELAXED));
        r.untimed=__atomic_load_n(&untimed_,__ATOMIC_RELAXED);
        r.invalid=__atomic_load_n(&invalid_,__ATOMIC_RELAXED);
        r.early=__atomic_load_n(&early_,__ATOMIC_RELAXED);
        r.polled=__atomic_load_n(&polled_,__ATOMIC_RELAXED);
        r.batched=__atomic_load_n(&batched_,__ATOMIC_RELAXED);
        r.slow=clock_.Slow();r.jumps=clock_.Jumps();
        r.pending=__atomic_load_n(&holding_,__ATOMIC_ACQUIRE)?1u:0u;
        r.num=clock_.Num();r.den=clock_.Den();
        r.st=Summarize(0,head,n,scratch);r.ex=Summarize(1,head,n,scratch);
        r.dr=Summarize(2,head,n,scratch);r.sg=Summarize(3,head,n,scratch);
        return r;
    }
};

/* The line machdep.piano_gpu_cp_timing prints, without stdio: five lines, the first the window, then one per span. The text
 * fits bytes in its entirety with its NUL or nothing is written and 0 returns. */
__attribute__((noinline)) inline size_t Format(char *out,size_t bytes,const Report &r)
{
    if(!out || !bytes)return 0;
    out[0]=0;
    size_t at=0;
    bool lost=false;
    const auto room=[&] {
        if(at+1<bytes)return true;
        lost=true;out[0]=0;
        return false;
    };
    const auto put=[&](const char *text) {
        for(size_t i=text?0:1;text && text[i];++i) {
            if(!room())return;
            out[at++]=text[i];
        }
    };
    const auto number=[&](uint64_t value) {
        char digits[24];
        unsigned n=0;
        do {digits[n++]=char('0'+value%10);value/=10;}while(value);
        while(n) {
            if(!room())return;
            out[at++]=digits[--n];
        }
    };
    const auto field=[&](const char *name,uint64_t value) {put(name);put("=");number(value);};
    const auto span=[&](const char *name,const Summary &s) {
        put("\n");put(name);
        field(" n",s.n);field(" mean",s.mean);field(" p50",s.p50);field(" p95",s.p95);field(" max",s.max);
    };
    put("cp-timing");
    field(" samples",r.samples);field(" seen",r.seen);field(" untimed",r.untimed);field(" invalid",r.invalid);
    field(" early",r.early);field(" slow",r.slow);field(" jumps",r.jumps);field(" pending",r.pending);
    put(" mach-per-tick=");number(r.num);put("/");number(r.den);
    put(" (us, last ");number(WindowSamples);put(" framed submissions)");
    span("submit-to-start",r.st);span("cp-exec",r.ex);span("fence-drain",r.dr);span("signal",r.sg);
    put("\n");
    if(lost)return 0;
    out[at]=0;
    return at;
}

}   /* namespace a830cptiming */
#endif
