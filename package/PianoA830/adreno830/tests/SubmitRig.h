/* SPDX-License-Identifier: MIT */
/* The real submit object, VM and rings over the software CP of A830FakeCp.h and an SMMU register peer: a test submits as clients do,
 * decides how far the GPU gets, and lets a recovery run in the driver's order. */
#ifndef SUBMIT_RIG_H
#define SUBMIT_RIG_H
#include "XnuMemoryFixture.h"
#include "A830FakeCp.h"
#include "Adreno830Status.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoSubmit.h"
#include <algorithm>
#include <memory>
#include <mutex>

/* The CPU's cache work has no meaning here, but that it was asked for has. One test file is one program, so the definitions live in its
 * header. */
struct RigCacheCalls {std::map<const void *,std::vector<NativeAdrenoCacheOperation>> owned;std::vector<NativeAdrenoCacheOperation> physical;};
inline RigCacheCalls rigCache;
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) {*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *at,size_t,NativeAdrenoCacheOperation op) {rigCache.owned[at].push_back(op);return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t,size_t,NativeAdrenoCacheOperation op) {rigCache.physical.push_back(op);return kIOReturnSuccess;}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *,size_t,bool) {return kIOReturnSuccess;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *,size_t,uint32_t *reset) {if(reset)*reset=0;return kIOReturnSuccess;}

/* SMMUv2 registers as memory. */
struct RigSmmu {
    enum : size_t {Bytes=0x40000,Bank=0x22000};
    uint32_t mmio[Bytes/4]={};
    ArmSmmu4KIo io{this,Bytes,
        [](void *c,size_t at,uint32_t *v) {std::memcpy(v,static_cast<RigSmmu *>(c)->mmio+at/4,4);return 0;},
        [](void *c,size_t at,uint64_t *v) {std::memcpy(v,static_cast<RigSmmu *>(c)->mmio+at/4,8);return 0;},
        [](void *c,size_t at,uint32_t v) {std::memcpy(static_cast<RigSmmu *>(c)->mmio+at/4,&v,4);return 0;},
        [](void *c,size_t at,uint64_t v) {std::memcpy(static_cast<RigSmmu *>(c)->mmio+at/4,&v,8);return 0;},
        [](void *) {return 0;}};
    ArmSmmu4KStreamState streams{};
    ArmSmmu4KContextConfig context{};
    ArmSmmu4KStream routes[2]={{2,0},{4,1}};
    RigSmmu()
    {
        mmio[0x20/4]=(1u<<30)|(1u<<27)|(4u<<9)|8;
        mmio[0x24/4]=0x40000010;mmio[0x28/4]=0x1433;mmio[0]=0x436;
        for(unsigned i=0;i<8;++i)mmio[(0xc00+4*i)/4]=0x20000;
        mmio[0x800/4]=1u<<31|9;mmio[0xc00/4]=3;
    }
    void attach(ArmSmmu4KLiveArena &arena,ArmSmmu4KLiveState &state)
    {
        context.lower=&arena.config;context.lower_tables=&state.tables;
        context.id0=mmio[0x20/4];context.id2=mmio[0x28/4];context.asid=1;context.coherent_walk=1;context.continue_after_fault=1;
        ArmSmmu4KContextConfig actual=context;
        ArmSmmu4KContextImage image;
        CHECK(ArmSmmu4KEncodeContext(&actual,&image)==ArmSmmu4KSuccess);
        mmio[0x1008/4]=image.cbar;mmio[0x1808/4]=image.cba2r;
        mmio[Bank/4]=image.sctlr;mmio[(Bank+0x10)/4]=image.tcr2;mmio[(Bank+0x30)/4]=image.tcr;
        std::memcpy(mmio+(Bank+0x20)/4,&image.ttbr0,8);
        std::memcpy(mmio+(Bank+0x28)/4,&image.ttbr1,8);
        mmio[(Bank+0x38)/4]=image.mair0;
        ArmSmmu4KStreamResult result;
        CHECK(!ArmSmmu4KAttachStreams(&io,&streams,routes,2,2,&context,&result));
    }
};

struct SubmitRig {
    enum : uint64_t {Va=0x800000,Bytes=0x40000,FreeVa=Va+Bytes,FreeBytes=0x10000};   /* FreeVa: nothing is mapped there */
    enum : uint32_t {Tag=uint32_t(Va>>8),Jobs=uint32_t(Bytes>>8)};   /* an IB's tag is Tag + n: n names the job */
    FakeCp cp;
    std::unique_ptr<RigSmmu> smmu=std::make_unique<RigSmmu>();
    NativeAdrenoMemory tables,object;
    ArmSmmu4KLiveArena arena;
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility visibility;
    NativeAdrenoVm vm;
    std::unique_ptr<uint32_t[]> store{new uint32_t[NativeAdrenoSubmitReplayStoreWords]};
    std::unique_ptr<NativeAdrenoSubmit> submit=std::make_unique<NativeAdrenoSubmit>();
    uint64_t handle=0;
    std::recursive_mutex locks[3];
    unsigned placed=0;                                 /* times the governor heard of work */
    std::vector<uint32_t> whole;                       /* jobs whose buffer does not say that the CP may leave it */
    size_t idle=0;                                     /* the object's device references without a job */

    SubmitRig()
    {
        adreno830_ext_inflight=NativeAdrenoSubmitMaxExtInflight;   /* the most a program may have */
        CHECK(!tables.allocate(32*4096,40,true,32*4096));
        CHECK(!NativeAdrenoPrepareSmmuMemory(&tables,32,40,Va,Bytes+FreeBytes,0,(Bytes+FreeBytes)/4096,&arena,&state,&visibility));
        smmu->attach(arena,state);
        NativeAdrenoVmRegion lower={&tables,&arena,&state};
        CHECK(!vm.attach(&smmu->io,&smmu->context,&smmu->streams,&lower,nullptr,32,1000));
        CHECK(!object.allocate(Bytes,40,false,Bytes) && !object.makeWriteCombined() && !vm.map(&object,0,Va,3,0,2,&handle));
        const NativeAdrenoSubmitLocks hooks={this,
            [](void *c,NativeAdrenoSubmitLock which) {static_cast<SubmitRig *>(c)->locks[which].lock();},
            [](void *c,NativeAdrenoSubmitLock which) {static_cast<SubmitRig *>(c)->locks[which].unlock();},
            [](void *c) {++static_cast<SubmitRig *>(c)->placed;}};
        CHECK(!submit->attachLocks(&hooks) && !submit->attachReplayStore(store.get(),NativeAdrenoSubmitReplayStoreWords));
        CHECK(!submit->attach(&vm,&cp.rings));
        submit->attachTiming(cp.timing());
        for(NativeAdrenoRing *ring=&cp.rings[0];ring<=&cp.rings[A830Rings::Count-1];++ring)
            CHECK(!ring->setTiming(uint64_t(GpuScratchIova)+a830cptiming::OffsetInScratch));
        cp.irq=[this] {cp.rings.look();retire();};
        idle=object.deviceReferences();
    }
    void retire() {CHECK(!submit->retireCompleted());}
    IOReturn trySubmit(uint32_t context,uint32_t queue,uint32_t n,uint32_t *fence,const NativeAdrenoStatus *owner=nullptr,
        std::vector<uint32_t> after={})
    {
        const NativeAdrenoSubmitBuffer ib={handle,Va+n*256,64,false,std::find(whole.begin(),whole.end(),n)==whole.end()};
        uint64_t pin=handle;
        NativeAdrenoSubmitHandles *none=nullptr;
        const NativeAdrenoSubmit::Pins pins={&pin,1,none,after.data(),uint32_t(after.size())};
        /* Range 0 is the render server's; its jobs are the desktop's. */
        const uint32_t range=context;
        return submit->submit(&ib,1,range*NativeAdrenoSubmitRangeQueues+queue,fence,nullptr,100+context,
            range?NativeAdrenoRingSourceExternal:NativeAdrenoRingSourceRender,
#ifdef ADRENO830_MACOS
            nullptr,
#endif
            owner,{},nullptr,&pins);
    }
    uint32_t job(uint32_t context,uint32_t queue,uint32_t n,const NativeAdrenoStatus *owner=nullptr,std::vector<uint32_t> after={})
    {
        uint32_t fence=0;
        const IOReturn status=trySubmit(context,queue,n,&fence,owner,after);
        if(status)std::fprintf(stderr,"submit %u/%u n %u: %#x\n",context,queue,n,unsigned(status));
        CHECK(!status && fence);
        return fence;
    }
    /* What WaitFence tells a client. */
    IOReturn result(uint32_t fence) {return submit->wait(fence,nullptr,0);}
    bool ok(uint32_t fence) {return result(fence)==kIOReturnSuccess;}
    bool open(uint32_t fence) {return result(fence)==kIOReturnTimeout;}
    bool gone(uint32_t fence) {return result(fence)==NativeAdrenoAbiFenceDiscarded;}
    void hangAt(uint32_t n) {cp.hang_at=Tag+n;}
    unsigned ran(uint32_t n) const {unsigned times=0;for(const uint32_t tag:cp.ran)times+=tag==Tag+n;return times;}
    /* As A830Recovery and the shell do it. */
    NativeAdrenoSubmitRewind recover(bool blame,uint32_t faulted=0)
    {
        NativeAdrenoSubmitRewind out;
        CHECK(!submit->halt());
        cp.rings.wipe();
        CHECK(!submit->rewind(blame,&out,faulted));
        cp.hang_at=0;cp.slow_switch=false;cp.drops=0;
        cp.recover();
        submit->resume();
        return out;
    }
    bool settled() {return !submit->outstanding() && object.deviceReferences()==idle;}
};
#endif
