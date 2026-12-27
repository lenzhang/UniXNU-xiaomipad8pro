/* SPDX-License-Identifier: MIT */
/* DRAM bandwidth by need. Whoever works the DRAM says what it needs now, the GPU excepted: its GMU votes for itself. The vote is the
 * sum of the averages and the highest peak, as Linux's interconnect does.
 *
 * Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
 * drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750/Sm8750BandwidthVotes.{h,cpp} (MIT) and drivers/soc/thermal/Governor.h
 * (kMemorySteps, BSD-2-Clause-Patent). There one object holds every user. On Piano the display, the storage, PCIe and video reach the
 * vote through PianoA830's host word and the CPU clusters through PianoThermal's own part of the same RPMh words, which the
 * transport adds up under the DRV-2 lock (Sm8750Rpmh.h). So the sum is a function both use, and the timed part, which only the
 * clusters need, is a class over its owner's locks, clock and thread calls. */
#ifndef SM8750_BANDWIDTH_VOTES_H
#define SM8750_BANDWIDTH_VOTES_H
#include <stdint.h>

struct Sm8750BandwidthRate {
    uint32_t average=0,peak=0;                         /* kB/s: of all channels, of each */
    bool operator==(const Sm8750BandwidthRate &) const=default;
};
enum : uint32_t {
    Sm8750BandwidthLowestPeak=547*4000,                /* sun.dtsi ddr-freq-table: 547 MHz, 4 bytes wide */
    Sm8750BandwidthHighestPeak=4761*4000,
};
constexpr Sm8750BandwidthRate Sm8750BandwidthMost(Sm8750BandwidthRate a,Sm8750BandwidthRate b)
{return {a.average>b.average?a.average:b.average,a.peak>b.peak?a.peak:b.peak};}
template<unsigned Users>
constexpr Sm8750BandwidthRate Sm8750BandwidthSum(const Sm8750BandwidthRate (&of)[Users])
{
    uint64_t average=0;
    uint32_t peak=0;
    for(const Sm8750BandwidthRate &need:of) {
        average+=need.average;
        if(need.peak>peak)peak=need.peak;
    }
    return {average<UINT32_MAX?uint32_t(average):UINT32_MAX,peak};
}

/* The DRAM's rate that a cluster needs at a frequency, up to each entry's: sun-v2.dtsi qcom_memlat, ddr, gold and prime. There gold
 * ends at 3686 MHz and the bandwidth monitor (bwmon) raises a DRAM found busy. Nothing measures it here, so gold's last step is the
 * most. kB/s of each channel, which is 4 bytes wide. */
constexpr uint32_t Sm8750ClusterMemoryKbps(unsigned cluster,uint32_t khz)
{
    struct Step {uint32_t khz,mhz;};
    constexpr Step steps[2][7]={
        {{748800,547},{960000,1353},{1363200,1555},{1785600,2092},{2572800,3187},{3072000,3686},{UINT32_MAX,4761}},
        {{614400,547},{1017600,1353},{1689600,2092},{2246400,3187},{2841600,3686},{3513600,4224},{UINT32_MAX,4761}},
    };
    const Step *step=steps[cluster];
    while(step->khz<khz)++step;
    return step->mhz*4000;
}

/* The clusters' vote. More counts once it lasted WindowMs, less after HoldMs without more. Port:
 *   uint64_t now(); uint64_t ticks(uint32_t ms);
 *   void lock(), unlock();             the state, short, interrupts off: scheduler callbacks take it
 *   void sendLock(), sendUnlock();     one vote at a time; may sleep
 *   uint32_t peak(unsigned user);      under lock: what the user needs now
 *   int send(uint32_t peak);           0 when the DRAM has it; may sleep
 *   void enter(); void enterAt(uint64_t); void cancel();   settle() on a thread: soon, at a time, not at that time any more. Two calls:
 *                                      a delayed entry takes the place of an immediate one still pending */
template<class Port,unsigned Users>
class Sm8750ClusterVotes final {
public:
    enum : uint32_t {
        /* A rise counts after this: memlat.c dev_data->sample_ms, which this tablet's stock memlat.ko has too. */
        WindowMs=8,
        HoldMs=64,                                     /* Linux icc-bwmon.c: lower after 16 windows of 4 ms below the threshold */
    };
    enum Reason : uint8_t {NotStarted=1,Sleep=2,Heat=4}; /* why nothing is voted */
    explicit constexpr Sm8750ClusterVotes(Port &port):port_(port) {}

    /* Any context that may wake a thread, so a scheduler callback too. The needs are read under the lock: of two callers the later one
     * reads the last. */
    void need()
    {
        port_.lock();
        if(withdrawn_) {port_.unlock();return;}        /* withdraw() reads them when it ends */
        const uint64_t now=port_.now();
        const uint32_t before=vote_;
        lookLocked(now);                               /* what lasted until now counts, although it ends */
        for(unsigned user=0;user<Users;++user)hearLocked(now,user,port_.peak(user));
        lookLocked(now);
        armLocked();
        const bool send=vote_!=before;
        port_.unlock();
        if(send)port_.enter();
    }
    /* Withdraw the vote, or vote again once no reason is left. The next settle() tells the DRAM. True: this made something to tell. */
    bool withdraw(Reason reason,bool on)
    {
        port_.lock();
        const uint8_t was=withdrawn_,is=uint8_t(on?was|reason:was&~reason);
        if(is!=was) {
            withdrawn_=is;
            if(!is) {
                for(unsigned user=0;user<Users;++user) {heard_[user]=counted_[user]=port_.peak(user);rose_[user]=0;}
                vote_=wanted(counted_);low_=false;
            }
            armLocked();
        }
        const bool send=is!=was && (!sent_valid_ || (is?0:vote_)!=report_.sent);
        port_.unlock();
        return send;
    }
    int settle()
    {
        port_.sendLock();
        int status=0;
        for(;;) {
            port_.lock();
            const uint64_t now=port_.now();
            if(!withdrawn_)lookLocked(now);
            const uint32_t peak=withdrawn_?0:vote_;
            const bool send=!sent_valid_ || peak!=report_.sent;
            if(!send || status) {
                retry_=send?now+port_.ticks(HoldMs):UINT64_MAX;
                armLocked();
                port_.unlock();
                break;
            }
            port_.unlock();
            status=port_.send(peak);
            port_.lock();
            if(status)++report_.failed;
            else {
                if(peak!=report_.sent)++(peak>report_.sent?report_.raised:report_.lowered);
                report_.sent=peak;
            }
            report_.error=status;
            sent_valid_=!status;
            port_.unlock();
        }
        port_.sendUnlock();
        return status;
    }
    struct Report {uint32_t wanted=0,sent=0,raised=0,lowered=0,failed=0;int error=0;};
    Report report()
    {
        port_.lock();
        Report r=report_;
        r.wanted=withdrawn_?0:vote_;
        port_.unlock();
        return r;
    }

private:
    Port &port_;
    uint8_t withdrawn_=NotStarted;                     /* Reason bits */
    uint32_t heard_[Users]={},counted_[Users]={};
    uint64_t rose_[Users]={};                          /* since when heard_ is more than counted_; 0: it is not */
    uint32_t vote_=0,high_=0;                          /* high_: the most needed since low_since_ */
    bool low_=false,sent_valid_=true;                  /* low_: less than vote_ is needed. Nothing is voted before the first send */
    uint64_t low_since_=0;
    uint64_t retry_=UINT64_MAX,armed_=UINT64_MAX;      /* when a vote that failed is tried again; when the later call comes */
    Report report_{};

    static uint32_t wanted(const uint32_t (&of)[Users])
    {
        uint32_t peak=Sm8750BandwidthLowestPeak;
        for(uint32_t need:of)if(need>peak)peak=need;
        return peak;
    }
    /* A burst that ends within the window never counted. */
    void hearLocked(uint64_t now,unsigned user,uint32_t peak)
    {
        heard_[user]=peak;
        if(peak<=counted_[user]) {counted_[user]=peak;rose_[user]=0;}
        else if(!rose_[user])rose_[user]=now;
    }
    /* What counts by now against what is voted. More at once; less from when it began, by the most that counted since. */
    void lookLocked(uint64_t now)
    {
        for(unsigned user=0;user<Users;++user)
            if(rose_[user] && now-rose_[user]>=port_.ticks(WindowMs)) {counted_[user]=heard_[user];rose_[user]=0;}
        if(low_ && now-low_since_>=port_.ticks(HoldMs)) {vote_=high_;low_=false;}
        const uint32_t want=wanted(counted_);
        if(want>vote_)vote_=want;
        if(want==vote_)low_=false;
        else if(low_)high_=want>high_?want:high_;
        else {low_=true;low_since_=now;high_=want;}
    }
    /* The later call for whatever comes first, and not at all when nothing does. A rise that the vote covers waits for nothing. */
    void armLocked()
    {
        uint64_t at=retry_;
        if(!withdrawn_) {
            const uint64_t hold=port_.ticks(HoldMs),window=port_.ticks(WindowMs);
            if(low_ && low_since_+hold<at)at=low_since_+hold;
            if(wanted(heard_)>vote_)
                for(uint64_t rose:rose_)if(rose && rose+window<at)at=rose+window;
        }
        if(at==armed_)return;
        armed_=at;
        if(at==UINT64_MAX)port_.cancel();
        else port_.enterAt(at);
    }
};
#endif
