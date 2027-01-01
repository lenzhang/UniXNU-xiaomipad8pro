/* SPDX-License-Identifier: MIT */
/* The DRAM's one vote with everyone at work at once: the GPU side's request and the needs of the display, Wi-Fi's PCIe link and storage
 * through the host vote (Sm8750RpmhHost), the CPU clusters through their own part of the same words (Sm8750ClusterVotes, the encoder
 * PianoThermal uses and Sm8750RpmhCpuIcc). What the DRAM holds is read from a model of the RSC after every step, against words written
 * out here: with the votes interleaved, with a transfer that never ends in the middle of them, and when all of them have left.
 * host-test: platform/sm8750/Sm8750Rpmh.c */
#include "../platform/sm8750/Sm8750BandwidthVotes.h"
#include "../platform/sm8750/Sm8750Rpmh.h"
#include "../../../PianoPower/CpuIcc.h"
#include <cstdio>
#include <cstdlib>
#include <map>

#define CHECK(x) do {if(!(x)) {std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}} while(0)

/* DRV-2 of an RSC v3: three ACTIVE TCSes. A transfer's words are the DRAM's when it ends. */
struct Rsc {
    enum : uint32_t {Wait=0x20,Control=0x24,Status=0x28,Enable=0x2c,Msg=0x34,Stride=24};
    std::map<uint32_t,uint32_t> regs,held;             /* held: what each BCM has */
    uint64_t now=0,ends=0;                             /* us */
    int slot=-1;
    bool stuck=false;
    unsigned sent=0;
    static uint32_t tcs(unsigned s) {return Sm8750RpmhTcsBase+s*Sm8750RpmhTcsStride;}
    Rsc()
    {
        regs[0]=3u<<16 | 7u<<8;
        regs[0x0c]=2u | 3u<<6 | 8u<<12 | 16u<<27;
        regs[Sm8750RpmhTcsBase]=0x87;
        for(unsigned s=0;s<8;++s)regs[tcs(s)+Status]=1;
    }
    void advance(uint64_t us)
    {
        now+=us;
        if(slot<0 || stuck || now<ends)return;
        const uint32_t b=tcs(unsigned(slot));
        for(unsigned i=0;i<16;++i) {
            if(!(regs[b+Enable]&(1u<<i)))continue;
            const uint32_t at=b+Msg+i*Stride;
            if(regs[at]==Sm8750RpmhMsgIdRead)regs[at+16]=held[regs[at+4]];
            else held[regs[at+4]]=regs[at+8];
            regs[at+12]=0x10100;
        }
        regs[b+Status]=1;regs[Sm8750RpmhTcsBase+4]|=1u<<slot;
        slot=-1;
    }
};
static Rsc rsc;
static uint32_t rscRead(void *,uint32_t reg) {CHECK(Sm8750RpmhDrv2Owner());return rsc.regs[reg];}
static void rscWrite(void *,uint32_t reg,uint32_t value)
{
    CHECK(Sm8750RpmhDrv2Owner());
    if(reg==Sm8750RpmhTcsBase+8) {rsc.regs[Sm8750RpmhTcsBase+4]&=~value;return;}
    rsc.regs[reg]=value;
    for(unsigned s=0;s<Sm8750RpmhActiveTcs;++s)
        if(reg==Rsc::tcs(s)+Rsc::Control && (value&Sm8750RpmhAmcTrigger)) {
            CHECK(rsc.slot<0);
            rsc.slot=int(s);rsc.ends=rsc.now+50;++rsc.sent;
            rsc.regs[Rsc::tcs(s)+Rsc::Status]=0;
            for(unsigned i=0;i<16;++i)rsc.regs[Rsc::tcs(s)+Rsc::Msg+i*Rsc::Stride+12]=0;
        }
}
static void rscDelay(void *,unsigned us) {rsc.advance(us);}
static const Sm8750RpmhIo io={nullptr,rscRead,rscWrite,rscDelay};

/* cmd-db's addresses, units, widths and clock domains on the SM8750. */
enum : uint32_t {SH1=0x5000c,SH0=0x50008,MC0=0x50004,ACV=0x50000};
static Sm8750RpmhResources resources()
{
    Sm8750RpmhResources r{};
    r.sh0={SH0,1000000,16,0,1,8};r.mc0={MC0,1000000,4,1,1,8};r.acv={ACV,1000000,4,1,1,8};
    return r;
}
static cpuicc::Path cpuPath()
{
    cpuicc::Path p;
    p.resources[0]={"SH1",0,SH1,1000000,4,0};p.resources[1]={"SH0",16,SH0,1000000,16,0};
    p.resources[2]={"MC0",4,MC0,1000000,4,1};p.resources[3]={"ACV",0,ACV,1000000,4,1};
    return p;
}

/* PianoThermal's part over a clock of the test. */
struct Clusters {
    uint32_t khz[2]={};
    uint64_t at=UINT64_MAX;
    unsigned entries=0;
    const cpuicc::Path path=cpuPath();
    uint64_t now() {return rsc.now;}
    uint64_t ticks(uint32_t ms) {return uint64_t(ms)*1000;}
    void lock() {} void unlock() {} void sendLock() {} void sendUnlock() {}
    uint32_t peak(unsigned c) {return Sm8750ClusterMemoryKbps(c,khz[c]);}
    int send(uint32_t kbps)
    {
        uint32_t mask=0;
        const Sm8750RpmhRequest request=path.request(kbps,mask);
        Sm8750RpmhResult result{};
        return Sm8750RpmhCpuIcc(&io,kbps?&request:nullptr,mask,&result);
    }
    void enter() {++entries;} void enterAt(uint64_t when) {at=when;} void cancel() {at=UINT64_MAX;}
};
static Clusters port;
static Sm8750ClusterVotes<Clusters,2> clusters(port);
static void run(uint32_t ms)
{
    for(const uint64_t end=rsc.now+uint64_t(ms)*1000;;) {
        if(port.entries) {port.entries=0;(void)clusters.settle();continue;}
        if(port.at<=rsc.now) {port.at=UINT64_MAX;(void)clusters.settle();continue;}
        if(rsc.now>=end)return;
        rsc.advance((port.at<end?port.at:end)-rsc.now);
    }
}

static Sm8750RpmhHost host;
static Sm8750BandwidthRate needs[3];                   /* the display, storage, PCIe */
static int hosts()
{
    const Sm8750BandwidthRate sum=Sm8750BandwidthSum(needs);
    return Sm8750RpmhHostDisplayDdr(&host,{sum.average,sum.peak});
}
/* What MC0 holds, in MB/s of a channel. The display alone is 820 of X, with the link 3009. */
enum : uint32_t {Full=Sm8750RpmhBcmVoteMask};       /* the top step, 19044, is more than the field holds */
static bool holds(uint32_t x,uint32_t y)
{
    const bool on=Sm8750BcmCommand(0,1,x,y)==(rsc.held[MC0]&0x3fffffffu);
    if(!on)std::fprintf(stderr,"MC0 %#x: X %u Y %u, expected %u %u\n",rsc.held[MC0],rsc.held[MC0]>>14&0x3fff,rsc.held[MC0]&0x3fff,x,y);
    return on;
}

int main()
{
    const Sm8750RpmhResources res=resources();
    constexpr Sm8750BandwidthRate panel{3280896,4257792},storage{0,5836800},link{4*2188800,2188800},none{};
    Sm8750RpmhHostInit(&host,&io,&res);
    needs[0]=panel;
    CHECK(!hosts() && !rsc.sent);                      /* the panel's goes with the first vote */
    CHECK(!Sm8750RpmhHostDdr(&host,2136718) && holds(820,4257));
    clusters.withdraw(clusters.NotStarted,false);
    CHECK(!clusters.settle() && holds(820,4257)); /* idle clusters ask less than the panel */

    /* Interleaved: the averages stay added, the highest peak counts, and who leaves takes only its own part. */
    port.khz[1]=4608000;clusters.need();               /* the prime cluster at its top */
    needs[1]=storage;
    CHECK(!hosts() && holds(820,5836));           /* storage first: the clusters' rise has not lasted yet */
    run(4);
    needs[2]=link;
    CHECK(!hosts() && holds(3009,5836));
    run(5);
    CHECK(clusters.report().sent==4761*4000 && holds(3009,Full));
    needs[1]=none;
    CHECK(!hosts() && !Sm8750RpmhHostDdr(&host,0) && (rsc.held[MC0]&0x3fff)==Full);
    port.khz[1]=0;clusters.need();
    run(63);
    CHECK((rsc.held[MC0]&0x3fff)==Full);
    run(2);
    CHECK(clusters.report().sent==Sm8750BandwidthLowestPeak && holds(3009,4257));

    /* A transfer that never ends: neither side's next word may pass it, and both are there once it did. */
    rsc.stuck=true;
    needs[1]=storage;
    CHECK(hosts()==Sm8750RpmhTimeout && host.ddr_retry && holds(3009,4257));
    port.khz[0]=3532800;clusters.need();
    run(20);
    CHECK(clusters.report().failed==1 && clusters.report().sent==Sm8750BandwidthLowestPeak && port.at!=UINT64_MAX);
    CHECK(hosts()==Sm8750RpmhBusy);
    rsc.stuck=false;
    run(65);
    CHECK(clusters.report().error==0 && clusters.report().sent==4761*4000 && (rsc.held[MC0]&0x3fff)==Full);
    CHECK(!hosts() && !host.ddr_retry);
    port.khz[0]=0;clusters.need();
    run(66);
    CHECK(holds(3009,5836));

    /* Everyone leaves: the clusters for a sleep, then storage, the link and the panel. Nothing of theirs stays behind. */
    CHECK(clusters.withdraw(clusters.Sleep,true) && !clusters.settle() && holds(3009,5836));
    CHECK((rsc.held[SH1]&0x3fff)<=1);
    needs[1]=none;CHECK(!hosts() && holds(3009,4257));
    needs[2]=none;CHECK(!hosts() && holds(820,4257));
    needs[0]=none;CHECK(!hosts() && holds(1,1));       /* the keepalive words */
    CHECK(!(rsc.held[ACV]&(1u<<29)) && port.at==UINT64_MAX && !Sm8750RpmhDrv2Owner());
    const unsigned sent=rsc.sent;
    run(1000);
    CHECK(rsc.sent==sent);

    /* UniXNU-piano (W-540): a tablet that must not use 4761 MHz. Everyone again, and the ADSP's start, which asks for all there is in both
     * numbers: MC0 never holds more than 4224 MHz (a field is kB/s / 1200 here, as on the tablets) nor an average that could add to it. */
    uint32_t skip=4761,most=0;
    Sm8750RpmhResources real=res;
    real.mc0.unit=real.sh0.unit=4800000;real.mc0.width=16;real.sh0.width=64;
    Sm8750RpmhDdrLeaveOut(MC0,4800000,16,&skip,&most);
    Sm8750RpmhHost limited;
    Sm8750RpmhHostInit(&limited,&io,&real);
    auto cpu=[](uint32_t kbps) {
        cpuicc::Path path=cpuPath();
        for(auto &bcm:path.resources) {bcm.unit=4800000;bcm.width=bcm.busWidth==16?64:16;}
        uint32_t mask=0;
        const Sm8750RpmhRequest request=path.request(kbps,mask);
        Sm8750RpmhResult result{};
        return Sm8750RpmhCpuIcc(&io,kbps?&request:nullptr,mask,&result);
    };
    CHECK(!Sm8750RpmhHostDdr(&limited,18597656) && holds(0,13750) && (rsc.held[SH0]&0x3fff)==15498);
    CHECK(!Sm8750RpmhHostDdr(&limited,0) && holds(1,1));
    CHECK(!cpu(4761*4000) && holds(0,13750) && (rsc.held[SH0]&0x3fff)==15870);
    limited.gpu_avg_kbps=4*9000000;
    CHECK(!Sm8750RpmhHostDisplayDdr(&limited,{4*9000000,4257792}) && holds(0,13750));  /* 9 + 9 GB/s of each channel */
    const Sm8750RpmhRequest adsp={{{MC0,Sm8750BcmCommand(1,1,Full,Full)}},1,1};
    Sm8750RpmhResult result{};
    CHECK(!Sm8750RpmhAdspIcc(&io,&adsp,0,&result) && (rsc.held[MC0]&0x1fffffff)==13750);
    CHECK(!cpu(0) && (rsc.held[MC0]&0x1fffffff)==13750);
    limited.gpu_avg_kbps=0;
    CHECK(!Sm8750RpmhHostDisplayDdr(&limited,{0,0}) && (rsc.held[MC0]&0x1fffffff)==13750);
    CHECK(!Sm8750RpmhAdspIcc(&io,nullptr,0,&result) && holds(1,1));
    std::puts("PASS: the DRAM's vote with the GPU, the display, storage, PCIe and the CPU clusters interleaved, a transfer that never ended, and all gone");
}
