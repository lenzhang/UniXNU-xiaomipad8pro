/* SPDX-License-Identifier: MIT */
/* The real ring, VM and submit object over a software SMMU and CP, for the tests of a ring's queues and its recovery
 * (test_ringrecovery.cpp). The CP runs the framed jobs one by one, as the hardware does: it stamps the start, then the end and the
 * tag, then writes the fence. The peers are test_submit.cpp's. */
#ifndef TEST_RINGWORLD_H
#define TEST_RINGWORLD_H
#include "XnuMemoryFixture.h"
#include "A830CpTiming.h"
#include "AdrenoPM4.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoFenceSeq.h"
#include "NativeAdrenoSubmit.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifndef CHECK
#define CHECK(x) do {if(!(x)) {std::fprintf(stderr,"%s:%d: CHECK failed: %s\n",__FILE__,__LINE__,#x);std::exit(1);}} while(0)
#endif

volatile uint32_t adreno830_ext_inflight=6;   /* a client may have several jobs in flight */
volatile uint64_t adreno830_gap_event_wakes=0,adreno830_gap_slice_wakes=0,adreno830_gap_wait_max_us=0,adreno830_gap_irq_missed=0;
volatile uint32_t adreno830_gap_jobs_peak=0;
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) {CHECK(out);*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation)
{CHECK(mapping && bytes);++fixture.cache_calls;return kIOReturnSuccess;}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool)
{return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation)
{CHECK(physical && bytes);++fixture.physical_calls;fixture.physical_bytes+=bytes;return kIOReturnSuccess;}

struct RingWorld {
    static constexpr size_t SmmuBytes=0x40000,Bank=0x22000;
    static constexpr uint64_t RingIova=0x100000,MemptrsIova=0x108000,BufferIova=0x800000,TimingIova=0x302800;
    static constexpr uint32_t Wptr=0x0807;
    uint32_t mmio[SmmuBytes/4]{};
    ArmSmmu4KIo smmu{this,SmmuBytes,
        [](void *c,size_t at,uint32_t *v) {*v=self(c).mmio[at/4];return 0;},
        [](void *c,size_t at,uint64_t *v) {std::memcpy(v,self(c).mmio+at/4,8);return 0;},
        [](void *c,size_t at,uint32_t v) {self(c).mmio[at/4]=v;return 0;},
        [](void *c,size_t at,uint64_t v) {std::memcpy(self(c).mmio+at/4,&v,8);return 0;},
        [](void *) {return 0;}};
    ArmSmmu4KStreamState streams{};
    ArmSmmu4KStream routes[2]={{2,0},{4,1}};
    ArmSmmu4KStreamResult routed{};
    ArmSmmu4KContextConfig bank{};
    ArmSmmu4KContextImage image{};
    ArmSmmu4KLiveArena arena;
    ArmSmmu4KLiveState live{};
    ArmSmmu4KLiveVisibility visibility;

    uint32_t words[8192]{},memptrs[1024]{},store[NativeAdrenoSubmitReplayStoreWords]{};
    alignas(8) uint32_t slots[a830cptiming::RingBytes/4]{};
    std::vector<uint32_t> regs=std::vector<uint32_t>(0x10000,0);
    uint64_t ticks=1000,us=0;
    bool dropWptr=false;       /* the AHB fence drops the write, as far as the CPU can tell */
    bool consumedAnyway=false; /* ... but the CP saw it */
    std::vector<uint32_t> ran; /* the fences of the jobs the CP began, in order */

    NativeAdrenoRingIo io{this,
        [](void *c,uint32_t reg,uint32_t v) {
            RingWorld &w=self(c);
            if(reg!=Wptr || !w.dropWptr || w.consumedAnyway)w.regs[reg]=v;
            return 0;
        },
        [](void *c,uint32_t reg,uint32_t *v) {*v=self(c).regs[reg];return 0;},
        [](void *) {return 0;},this,
        [](void *c,int,uint32_t *status) {*status=self(c).dropWptr?1u:0u;return 0;},nullptr};
    NativeAdrenoRingCache cache{this,[](void *,const volatile uint32_t *,size_t) {return 0;},
        [](void *,volatile uint32_t *,size_t) {return 0;}};
    NativeAdrenoRingClock clock{this,[](void *c) {return self(c).us;},[](void *c) {self(c).us+=1000;return 0;}};
    /* Members below use the memory above, so they go first. */
    NativeAdrenoMemory tables,object;
    NativeAdrenoVm vm;
    NativeAdrenoRing ring;
    NativeAdrenoSubmit submit;
    uint64_t handle=0;

    static RingWorld &self(void *c) {return *static_cast<RingWorld *>(c);}
    explicit RingWorld(bool timed=true)
    {
        mmio[0x20/4]=(1u<<30)|(1u<<27)|(4u<<9)|8;
        mmio[0x24/4]=0x40000010;mmio[0x28/4]=0x1433;mmio[0]=0x436;
        for(unsigned i=0;i<8;++i)mmio[(0xc00+4*i)/4]=0x20000;
        mmio[0x800/4]=1u<<31|9;mmio[0xc00/4]=3;
        CHECK(!tables.allocate(32*4096,40,true,32*4096));
        CHECK(!NativeAdrenoPrepareSmmuMemory(&tables,32,40,0x800000,65536,0,16,&arena,&live,&visibility));
        bank.lower=&arena.config;bank.lower_tables=&live.tables;bank.id0=mmio[0x20/4];bank.id2=mmio[0x28/4];
        bank.asid=1;bank.coherent_walk=1;bank.stall_on_fault=0;bank.continue_after_fault=1;
        CHECK(ArmSmmu4KEncodeContext(&bank,&image)==ArmSmmu4KSuccess);
        mmio[0x1008/4]=image.cbar;mmio[0x1808/4]=image.cba2r;
        mmio[Bank/4]=image.sctlr;mmio[(Bank+0x10)/4]=image.tcr2;mmio[(Bank+0x30)/4]=image.tcr;
        std::memcpy(mmio+(Bank+0x20)/4,&image.ttbr0,8);std::memcpy(mmio+(Bank+0x28)/4,&image.ttbr1,8);
        mmio[(Bank+0x38)/4]=image.mair0;
        CHECK(!ArmSmmu4KAttachStreams(&smmu,&streams,routes,2,2,&bank,&routed));
        NativeAdrenoVmRegion lower={&tables,&arena,&live};
        CHECK(!vm.attach(&smmu,&bank,&streams,&lower,nullptr,32,1000));
        vm.setFenceSource(&memptrs[1]);
        CHECK(!object.allocate(8192,40,false,8192) && !object.makeWriteCombined());
        CHECK(!vm.map(&object,0,BufferIova,3,0,2,&handle));
        CHECK(!ring.attach(&io,&cache,words,sizeof words,RingIova,memptrs,sizeof memptrs,MemptrsIova));
        CHECK(!submit.attach(&vm,&ring) && !submit.attachReplayStore(store,NativeAdrenoSubmitReplayStoreWords));
        if(timed) {CHECK(!ring.setTiming(TimingIova));submit.attachTiming(slots);}
    }
    /* One job of a client's queue. Each client has its own address range and its own context. */
    static uint32_t contextOf(uint32_t client) {return 100+client;}
    uint32_t job(uint32_t client,uint32_t queue=0,IOReturn want=kIOReturnSuccess,uint32_t source=NativeAdrenoRingSourceExternal)
    {
        const NativeAdrenoSubmitBuffer buffer={handle,BufferIova,256};
        uint32_t fence=0;
        CHECK(submit.submit(&buffer,1,client*NativeAdrenoSubmitRangeQueues+queue,&fence,nullptr,contextOf(client),source
#ifdef ADRENO830_MACOS
            ,nullptr
#endif
            )==want);
        return fence;
    }
    uint32_t done() const {return __atomic_load_n(&memptrs[1],__ATOMIC_ACQUIRE);}
    uint64_t *stamp(uint32_t fence,uint32_t word)
    {return reinterpret_cast<uint64_t *>(slots+a830cptiming::SlotWords*(fence&(a830cptiming::Slots-1))+word);}
    /* The CP begins the job after the completed one. */
    uint32_t begin()
    {
        const uint32_t fence=NativeAdrenoNextFence(done());
        *stamp(fence,a830cptiming::StartWord)=ticks+=20;
        ran.push_back(fence);
        return fence;
    }
    void end()
    {
        const uint32_t fence=NativeAdrenoNextFence(done());
        *stamp(fence,a830cptiming::EndWord)=ticks+=100;
        *stamp(fence,a830cptiming::DoneWord)=ticks+=10;
        slots[a830cptiming::SlotWords*(fence&(a830cptiming::Slots-1))+a830cptiming::TagWord]=fence;
        memptrs[3]=fence;
        __atomic_store_n(&memptrs[1],fence,__ATOMIC_RELEASE);
        if(fence==ring.lastSubmitted())memptrs[0]=regs[Wptr];
    }
    void finish(uint32_t last) {while(int32_t(last-done())>0) {begin();end();}}
    unsigned runs(uint32_t fence) const {unsigned n=0;for(const uint32_t f:ran)n+=f==fence;return n;}
    IOReturn wait(uint32_t fence) {return submit.wait(fence,&clock,0);}
    /* A830Recovery's steps on the ring: close, stop, plan, restart, replay, open. */
    template<class Before> NativeAdrenoSubmitPlan recover(bool charge,Before beforeStop)
    {
        CHECK(!submit.halt(nullptr));
        beforeStop();
        NativeAdrenoSubmitPlan plan{};
        CHECK(!submit.plan(charge,&plan));
        CHECK(!ring.recover(nullptr,&plan.restart));
        dropWptr=consumedAnyway=false;
        CHECK(!submit.replay(nullptr));
        submit.resume();
        return plan;
    }
    NativeAdrenoSubmitPlan recover(bool charge) {return recover(charge,[] {});}
};
#endif
