/* SPDX-License-Identifier: MIT */
/* UniXNU-piano (2026-12-08, memory policy A1, claude/next): every client BO is charged to its client's task at BoAlloc (setOwnership with
 * the graphics ledger tag and VM_LEDGER_FLAG_FROM_KERNEL, NativeAdrenoMemory::chargeOwnership), and nothing of the kernel's is. The double
 * keeps xnu's rule (tests/XnuMemoryFixture.h): a named entry is charged only when it is fully owned, which is what a
 * kIOMemoryPageable|kIOMemoryPurgeable entry is (this line's BO entries): on this line the call CHARGES, for a whole BO and for every part
 * of a split one. An entry that is not purgeable (main's kind, fixture.entries_not_purgeable) is refused, counted, and the BO goes on as
 * before. Park, volatile, purge and resume keep the owner. Through NativeAdrenoMemory and through the real user client over the software
 * SMMU/CP peers. No IOKit.
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp NativeAdrenoSubmit.cpp NativeAdrenoUserClient.cpp NativeAdrenoTimer.cpp Adreno830Status.cpp */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoPoolBypass.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
static unsigned checks;
#define CHECK(x) do {++checks;if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
#define SMMU_BYTES 0x40000
#define CB 0x22000
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{CHECK(out);*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    CHECK(mapping && bytes && !(((uintptr_t)mapping|bytes)&4095));
    CHECK(op==NativeAdrenoClean || op==NativeAdrenoCleanInvalidate || op==NativeAdrenoInvalidate);
    ++fixture.cache_calls;
    return fixture.cache_calls==fixture.cache_fail_call?kIOReturnIOError:kIOReturnSuccess;
}
static uint32_t mmio[SMMU_BYTES/4];
static struct {unsigned calls,fail_call,after;} mf;
static ArmSmmu4KIo smmuio;
static ArmSmmu4KStreamState streams;
static ArmSmmu4KStream routes[2]={{2,0},{4,1}};
static ArmSmmu4KStreamResult route_result;
static ArmSmmu4KContextConfig context;
static ArmSmmu4KContextImage context_image;
static int mevent(void){return ++mf.calls==mf.fail_call;}
static int mread32(void *c,size_t at,uint32_t *v)
{CHECK(c==&mf && at%4==0 && at<=SMMU_BYTES-4);if(mevent())return 1;*v=mmio[at/4];return 0;}
static int mread64(void *c,size_t at,uint64_t *v)
{CHECK(c==&mf && at%8==0 && at<=SMMU_BYTES-8);if(mevent())return 1;std::memcpy(v,mmio+at/4,8);return 0;}
static int mwrite32(void *c,size_t at,uint32_t v)
{CHECK(c==&mf && at%4==0 && at<=SMMU_BYTES-4);int f=mevent();if(f && !mf.after)return 1;mmio[at/4]=v;return f;}
static int mwrite64(void *c,size_t at,uint64_t v)
{CHECK(c==&mf && at%8==0 && at<=SMMU_BYTES-8);int f=mevent();if(f && !mf.after)return 1;std::memcpy(mmio+at/4,&v,8);return f;}
static int mbarrier(void *c){CHECK(c==&mf);return mevent();}
struct CpPeer {
    std::vector<uint32_t> regs,writes;
    unsigned publish=0,acquire=0,barriers=0,fail_publish=0;
    CpPeer():regs(0x10000,0){}
};
static CpPeer cp;
static uint64_t clock_us=0;
static int cwrite(void *c,uint32_t reg,uint32_t v)
{CHECK(c==&cp && reg<cp.regs.size());cp.regs[reg]=v;cp.writes.push_back(reg);return 0;}
static int cread(void *c,uint32_t reg,uint32_t *v)
{CHECK(c==&cp && v && reg<cp.regs.size());*v=cp.regs[reg];return 0;}
static int cbarrier(void *c){CHECK(c==&cp);++cp.barriers;return 0;}
static int cpublish(void *c,const volatile uint32_t *w,size_t bytes)
{CHECK(c==&cp && w && bytes && bytes<=32768);++cp.publish;return cp.publish==cp.fail_publish;}
static int cacquire(void *c,volatile uint32_t *w,size_t bytes)
{CHECK(c==&cp && w && bytes>=8 && bytes<=4096);++cp.acquire;return 0;}
static uint64_t cnow(void *c){CHECK(c==&cp);return clock_us;}
static int cidle(void *c){CHECK(c==&cp);clock_us+=1000;return 0;}
struct Path {
    NativeAdrenoMemory tables;
    ArmSmmu4KLiveArena arena;
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility visibility;
    NativeAdrenoVm vm;
    NativeAdrenoRing ring;
    NativeAdrenoSubmit execbuf;
    NativeAdrenoUserClient client;
};
static uint32_t ringmem[8192],fencemem[1024];
static NativeAdrenoRingIo ringio{&cp,cwrite,cread,cbarrier,nullptr,nullptr,nullptr};
static NativeAdrenoRingCache ringcache{&cp,cpublish,cacquire};
static NativeAdrenoRingClock ringclock{&cp,cnow,cidle};
static void smmuReset(void)
{
    std::memset(mmio,0,sizeof(mmio));mf={};streams=(ArmSmmu4KStreamState){};
    smmuio=(ArmSmmu4KIo){&mf,SMMU_BYTES,mread32,mread64,mwrite32,mwrite64,mbarrier};
    mmio[0x20/4]=(1u<<30)|(1u<<27)|(4u<<9)|8;
    mmio[0x24/4]=0x40000010;mmio[0x28/4]=0x1433;mmio[0]=0x436;
    for(unsigned i=0;i<8;++i)mmio[(0xc00+4*i)/4]=0x20000;
    mmio[0x800/4]=1u<<31|9;mmio[0xc00/4]=3;
}
/* The GPU address space of these tests: 0x800000 + 64 KiB (the arena: 16 pages), for windows small enough to map into. */
enum : uint64_t {Base=0x800000,ArenaBytes=0x10000};
static int failed(int step,int status)
{
    std::fprintf(stderr,"exposed: step %d returned %d\n",step,status);
    return status?status:kIOReturnBadArgument;
}
static int exposed(Path &p,uint32_t output_bits=36)
{
    smmuReset();cp=CpPeer{};clock_us=0;
    std::memset(ringmem,0xef,sizeof(ringmem));std::memset(fencemem,0,sizeof(fencemem));
    int status=p.tables.allocate(32*4096,40,true,32*4096);
    if(status)return failed(1,status);
    status=NativeAdrenoPrepareSmmuMemory(&p.tables,32,40,Base,ArenaBytes,0,16,&p.arena,&p.state,&p.visibility);
    if(status)return failed(2,status);
    context=(ArmSmmu4KContextConfig){.lower=&p.arena.config,.lower_tables=&p.state.tables,
        .id0=mmio[0x20/4],.id2=mmio[0x28/4],.asid=1,.coherent_walk=1,
        .stall_on_fault=0,.continue_after_fault=1};
    ArmSmmu4KContextConfig actual=context;
    CHECK(ArmSmmu4KEncodeContext(&actual,&context_image)==ArmSmmu4KSuccess);
    mmio[0x1008/4]=context_image.cbar;mmio[0x1808/4]=context_image.cba2r;
    mmio[CB/4]=context_image.sctlr;mmio[(CB+0x10)/4]=context_image.tcr2;mmio[(CB+0x30)/4]=context_image.tcr;
    std::memcpy(mmio+(CB+0x20)/4,&context_image.ttbr0,8);
    std::memcpy(mmio+(CB+0x28)/4,&context_image.ttbr1,8);
    mmio[(CB+0x38)/4]=context_image.mair0;
    status=ArmSmmu4KAttachStreams(&smmuio,&streams,routes,2,2,&context,&route_result);
    if(status)return failed(3,status);
    NativeAdrenoVmRegion lower={&p.tables,&p.arena,&p.state};
    status=p.vm.attach(&smmuio,&context,&streams,&lower,nullptr,1024,1000);
    if(status)return failed(4,status);
    p.vm.setFenceSource(&fencemem[1]);
    status=p.ring.attach(&ringio,&ringcache,ringmem,sizeof(ringmem),0x100000,fencemem,sizeof(fencemem),0x108000);
    if(status)return failed(5,status);
    status=p.execbuf.attach(&p.vm,&p.ring);
    if(status)return failed(6,status);
    status=p.client.open(NativeAdrenoAbiVersion,&p.vm,&p.execbuf,&p.ring,32,output_bits);
    return status?failed(7,status):kIOReturnSuccess;
}

/* Three tasks that stand for three clients: only their addresses matter to the driver. */
static int taskA,taskB,taskC;
static const task_t A=&taskA,B=&taskB,C=&taskC;
static uint64_t own(unsigned i) {return native_adreno_ownership[i];}
static size_t calls() {return fixture.ownership.size();}
/* Whether call `at` charged `descriptor` to `task` with the policy's tag and flag, and what xnu answered. */
static bool callIs(size_t at,IOBufferMemoryDescriptor *descriptor,task_t task,IOReturn status)
{
    if(at>=fixture.ownership.size())return false;
    const auto &call=fixture.ownership[at];
    return call.descriptor==descriptor && call.task==task && call.tag==kIOMemoryLedgerTagGraphics &&
           call.flags==VM_LEDGER_FLAG_FROM_KERNEL && call.status==status;
}
static std::string row0()
{
    char line[NativeAdrenoP0bLineBytes];
    const int n=NativeAdrenoBackingLine(0,line,sizeof line);
    CHECK(n>0 && size_t(n)<sizeof line && std::strlen(line)==size_t(n));
    return line;
}
static bool has(const std::string &text,const char *part) {return text.find(part)!=std::string::npos;}
/* The purgeable state of a BO's entry (every part's, which must agree) through the double. */
static unsigned stateOf(NativeAdrenoMemory &bo)
{
    if(bo.partsView()) {
        const unsigned first=bo.partsView()->parts[0]->purgeable;
        for(auto *part:bo.partsView()->parts)CHECK(part->purgeable==first);
        return first;
    }
    return bo.descriptor()->purgeable;
}
/* Every named entry of a BO has `task` as its owner (the double's vo_owner), or none when null. */
static bool ownedBy(NativeAdrenoMemory &bo,task_t task)
{
    if(bo.partsView()) {
        for(auto *part:bo.partsView()->parts)if(part->owner!=task)return false;
        return true;
    }
    return bo.descriptor()->owner==task;
}
int main()
{
    fixture.mode=ScatterUnlessContiguous;        /* the tablet: one physical page per span */
    /* The kernel's own objects are never charged, whatever backs them: a contiguous kernel buffer, scattered kernel pages (the
     * physical-mask descriptors of allocate()), and a user BO that names no task. */
    {
        NativeAdrenoMemory contiguous;
        CHECK(contiguous.allocate(1u<<20,36,true,1u<<20)==kIOReturnSuccess && !contiguous.unmapped() && contiguous.release()==kIOReturnSuccess);
        NativeAdrenoMemory scattered;
        CHECK(scattered.allocate(1u<<20,36,false,1u<<20)==kIOReturnSuccess && scattered.release()==kIOReturnSuccess);
        NativeAdrenoMemory unnamed;
        CHECK(unnamed.allocateUser(1u<<20,36,1u<<20,false)==kIOReturnSuccess && ownedBy(unnamed,nullptr) && unnamed.release()==kIOReturnSuccess);
    }
    CHECK(!calls() && !own(0) && !own(1) && !own(2) && !fixture.task_references && !fixture.task_deallocates);
    /* A whole client BO on this line (kIOMemoryPageable|kIOMemoryPurgeable): one call after prepare(), on its own descriptor, with
     * the client's task, the graphics tag and the kernel flag, and it CHARGES; one task reference for the BO; the charge stays while
     * the device holds the BO and goes with its release. */
    {
        NativeAdrenoMemory bo;
        const size_t bytes=size_t(2)<<20;
        CHECK(bo.allocateUser(bytes,36,bytes,false,nullptr,A)==kIOReturnSuccess && bo.unmapped() && bo.partCount()==1 && bo.spanCount()==bytes/4096);
        CHECK(calls()==1 && callIs(0,bo.descriptor(),A,kIOReturnSuccess) && ownedBy(bo,A));
        CHECK(own(0)==bytes && own(1)==1 && own(2)==0 && own(3)==0 && fixture.task_references==1 && !fixture.task_deallocates);
        CHECK(has(row0()," charged=2M ownership-fails=0"));
        CHECK(bo.holdForDevice()==kIOReturnSuccess && bo.release()==kIOReturnBusy && own(0)==bytes && !fixture.task_deallocates);
        CHECK(bo.retireAfterQuiescence()==kIOReturnSuccess && bo.release()==kIOReturnSuccess);
        CHECK(!own(0) && own(1)==1 && fixture.task_deallocates==1 && fixture.task_references==1);
    }
    /* park / volatile / purge / resume keep the owner: no second call, no second reference, the charge as it was, the entry's owner
     * unchanged in every state (nonvolatile, volatile, empty), and the entry is charged once for its whole life. */
    {
        NativeAdrenoMemory bo;
        const size_t bytes=size_t(1)<<20;
        const size_t before=calls();
        CHECK(bo.allocateUser(bytes,36,bytes,false,nullptr,A)==kIOReturnSuccess && calls()==before+1 && own(0)==bytes);
        const uint64_t refs=fixture.task_references,entries=own(1);
        CHECK(bo.parkable() && bo.park()==kIOReturnSuccess && bo.parked());
        CHECK(ownedBy(bo,A) && own(0)==bytes && calls()==before+1 && fixture.task_references==refs);
        uint32_t previous=0;
        CHECK(bo.setPurgeable(NativeAdrenoPurgeableVolatile,&previous)==kIOReturnSuccess && previous==NativeAdrenoPurgeableNonVolatile);
        CHECK(bo.volatileBacking() && stateOf(bo)==kIOMemoryPurgeableVolatile && ownedBy(bo,A) && own(0)==bytes && calls()==before+1);
        CHECK(bo.setPurgeable(NativeAdrenoPurgeableEmpty,&previous)==kIOReturnSuccess && stateOf(bo)==kIOMemoryPurgeableEmpty);
        CHECK(ownedBy(bo,A) && own(0)==bytes && own(1)==entries && calls()==before+1 && fixture.task_references==refs);
        CHECK(bo.setPurgeable(NativeAdrenoPurgeableNonVolatile,&previous)==kIOReturnSuccess && previous==NativeAdrenoPurgeableEmpty);
        CHECK(bo.resume(36)==kIOReturnSuccess && bo.parkable() && ownedBy(bo,A) && own(0)==bytes && calls()==before+1);
        /* a second park/resume round: still the one charge */
        CHECK(bo.park()==kIOReturnSuccess && bo.resume(36)==kIOReturnSuccess && calls()==before+1 && own(1)==entries && own(2)==0);
        /* a BO released while volatile (not woken): the charge and the reference go with it */
        CHECK(bo.park()==kIOReturnSuccess && bo.setPurgeable(NativeAdrenoPurgeableVolatile,&previous)==kIOReturnSuccess);
        const unsigned gives=fixture.task_deallocates;
        CHECK(bo.release()==kIOReturnSuccess && !own(0) && fixture.task_deallocates==gives+1 && fixture.task_references==refs);
    }
    CHECK(!own(0) && fixture.task_deallocates==fixture.task_references);
    /* A split BO (GPU-PAGED P1b): every part's named entry is charged to the same task, one task reference for the BO, the BO's bytes
     * charged once; the parts keep the owner through park, volatile, purge and resume. */
    native_adreno_wire_workers=3;
    {
        NativeAdrenoMemory bo;
        const size_t bytes=size_t(8)<<20;
        const size_t before=calls();
        const uint64_t refs=fixture.task_references,entries=own(1);
        CHECK(bo.allocateUser(bytes,36,bytes,false,nullptr,A)==kIOReturnSuccess && bo.partCount()>=2 && bo.descriptor()==nullptr);
        const unsigned count=bo.partCount();
        size_t charged=0;bool every=calls()==before+count;
        for(unsigned i=0;i<count;++i) {
            const auto &call=fixture.ownership[before+i];
            every=every && call.task==A && call.tag==kIOMemoryLedgerTagGraphics && call.flags==VM_LEDGER_FLAG_FROM_KERNEL &&
                call.status==kIOReturnSuccess && call.descriptor==bo.partsView()->parts[i];
            charged+=call.descriptor->getLength();
        }
        CHECK(every && charged==bytes && own(0)==bytes && own(1)==entries+count && own(2)==0 && fixture.task_references==refs+1);
        CHECK(ownedBy(bo,A));
        uint32_t previous=0;
        CHECK(bo.park()==kIOReturnSuccess && bo.setPurgeable(NativeAdrenoPurgeableVolatile,&previous)==kIOReturnSuccess);
        CHECK(bo.setPurgeable(NativeAdrenoPurgeableEmpty,&previous)==kIOReturnSuccess && stateOf(bo)==kIOMemoryPurgeableEmpty);
        CHECK(ownedBy(bo,A) && own(0)==bytes && calls()==before+count && fixture.task_references==refs+1);
        CHECK(bo.setPurgeable(NativeAdrenoPurgeableNonVolatile,&previous)==kIOReturnSuccess && bo.resume(36)==kIOReturnSuccess);
        CHECK(ownedBy(bo,A) && own(0)==bytes && calls()==before+count && own(1)==entries+count);
        const unsigned gives=fixture.task_deallocates;
        CHECK(bo.release()==kIOReturnSuccess && !own(0) && fixture.task_deallocates==gives+1);
    }
    /* A split BO whose wiring fails charges nothing and leaves no reference. */
    {
        const size_t before=calls();const uint64_t entries=own(1),refs=fixture.task_references;
        fixture.prepare_fail=true;
        NativeAdrenoMemory bo;
        CHECK(bo.allocateUser(size_t(8)<<20,36,size_t(8)<<20,false,nullptr,A)!=kIOReturnSuccess);
        fixture.prepare_fail=false;
        CHECK(calls()==before && own(1)==entries && !own(0) && fixture.task_references==refs && !bo.quarantined());
    }
    native_adreno_wire_workers=0;
    /* An entry that is not fully owned (not created purgeable: main's kind): xnu refuses the call, the BO is the client's as before,
     * the refusal is counted with its status, and no task reference is kept. */
    fixture.entries_not_purgeable=true;
    {
        NativeAdrenoMemory bo;
        const size_t bytes=size_t(1)<<20,before=calls();
        const uint64_t entries=own(1),refs=fixture.task_references;
        CHECK(bo.allocateUser(bytes,36,bytes,false,nullptr,A)==kIOReturnSuccess);
        CHECK(bo.unmapped() && bo.spanCount()==bytes/4096 && bo.holdForDevice()==kIOReturnSuccess && bo.retireAfterQuiescence()==kIOReturnSuccess);
        CHECK(calls()==before+1 && callIs(before,bo.descriptor(),A,kKernInvalidArgument) && ownedBy(bo,nullptr));
        CHECK(own(2)==1 && own(3)==uint64_t(kKernInvalidArgument) && !own(0) && own(1)==entries && fixture.task_references==refs);
        CHECK(has(row0()," charged=0M ownership-fails=1"));
        CHECK(bo.release()==kIOReturnSuccess && !own(0) && fixture.task_deallocates==fixture.task_references);
    }
    fixture.entries_not_purgeable=false;
    /* Through the real user client: the connection's owning task is the one charged, each connection its own; the kernel's own
     * objects (the connection's page tables) and a client BO that takes the physical-mask path are not; a connection that names no
     * task charges nobody; the reference goes back with the BO. */
    const uint64_t refs0=fixture.task_references,gives0=fixture.task_deallocates;
    const size_t calls0=calls();
    Path p;CHECK(exposed(p)==kIOReturnSuccess && calls()==calls0);
    NativeAdrenoMemory::setUnmappedUser(true);      /* to the named entry (piano-gpu-user-vm=1, the daily line) */
    const NativeAdrenoAbiBoAlloc alloc{uint64_t(1)<<20,12,0};
    NativeAdrenoAbiBoAllocReply nobody{};
    CHECK(p.client.allocBo(&alloc,&nobody)==kIOReturnSuccess && calls()==calls0);   /* a connection that names no task */
    p.client.setOwnerTask(B);
    NativeAdrenoAbiBoAllocReply mine{};
    CHECK(p.client.allocBo(&alloc,&mine)==kIOReturnSuccess);
    NativeAdrenoMemory *bo=p.client.memoryOf(mine.handle);
    CHECK(bo && calls()==calls0+1 && callIs(calls0,bo->descriptor(),B,kIOReturnSuccess) && own(0)==size_t(1)<<20 &&
          fixture.task_references==refs0+1);
    NativeAdrenoUserClient other;
    CHECK(other.open(NativeAdrenoAbiVersion,&p.vm,&p.execbuf,&p.ring,32,36)==kIOReturnSuccess);
    other.setOwnerTask(C);
    NativeAdrenoAbiBoAllocReply theirs{};
    CHECK(other.allocBo(&alloc,&theirs)==kIOReturnSuccess && calls()==calls0+2 &&
          callIs(calls0+1,other.memoryOf(theirs.handle)->descriptor(),C,kIOReturnSuccess));
    CHECK(own(0)==size_t(2)<<20 && fixture.task_references==refs0+2 && has(row0()," charged=2M ownership-fails=1"));   /* the one refusal is the not-purgeable block's */
    p.client.setOwnerTask(C);                        /* what a connection charges to is its own */
    NativeAdrenoAbiBoAllocReply switched{};
    CHECK(p.client.allocBo(&alloc,&switched)==kIOReturnSuccess && calls()==calls0+3 &&
          callIs(calls0+2,p.client.memoryOf(switched.handle)->descriptor(),C,kIOReturnSuccess));
    /* the BO's park through the user client's own BO keeps the charge and the owner (the paged BoSetPurgeable path needs the paged VM,
     * test_p1vm's; the purgeable states are checked on NativeAdrenoMemory above) */
    CHECK(other.memoryOf(theirs.handle)->park()==kIOReturnSuccess && ownedBy(*other.memoryOf(theirs.handle),C) &&
          own(0)==size_t(3)<<20 && calls()==calls0+3 && other.memoryOf(theirs.handle)->resume(36)==kIOReturnSuccess &&
          ownedBy(*other.memoryOf(theirs.handle),C) && calls()==calls0+3);
    NativeAdrenoAbiBoFree a{mine.handle},b{nobody.handle},c{theirs.handle},d{switched.handle};
    CHECK(p.client.freeBo(&a)==kIOReturnSuccess && own(0)==size_t(2)<<20 && fixture.task_deallocates==gives0+1);
    CHECK(p.client.freeBo(&b)==kIOReturnSuccess && fixture.task_deallocates==gives0+1);   /* never charged: no reference to give back */
    CHECK(other.freeBo(&c)==kIOReturnSuccess && fixture.task_deallocates==gives0+2);
    CHECK(p.client.freeBo(&d)==kIOReturnSuccess && !own(0) && fixture.task_deallocates==gives0+3 && fixture.task_references==refs0+3);
    /* review P1: the bound is never a refusal to the client. A BO it turns away (here, the live-byte budget being full) goes on the
     * page list, which memory policy A1 does charge, and the page list is not counted against the budget. */
    const uint64_t live0=native_adreno_chunk_live;
    const uint64_t turned=native_adreno_chunk_stats[4],fellback=native_adreno_chunk_stats[3];
    native_adreno_chunk_live=NativeAdrenoChunkBudgetBytes;
    p.client.setOwnerTask(B);
    const NativeAdrenoAbiBoAlloc aligned{uint64_t(1)<<20,16,0};   /* the alignment a Direct BO asks for, so chunks are tried */
    NativeAdrenoAbiBoAllocReply bounded{};
    CHECK(p.client.allocBo(&aligned,&bounded)==kIOReturnSuccess && bounded.handle);
    NativeAdrenoMemory *pageList=p.client.memoryOf(bounded.handle);
    CHECK(pageList && !pageList->chunked() && native_adreno_chunk_stats[4]==turned+1 &&
          native_adreno_chunk_stats[3]==fellback+1 && native_adreno_chunk_live==NativeAdrenoChunkBudgetBytes);
    CHECK(calls()==calls0+4 && callIs(calls0+3,pageList->descriptor(),B,kIOReturnSuccess) && own(0)==uint64_t(1)<<20 &&
          fixture.task_references==refs0+4);
    native_adreno_chunk_live=live0;
    NativeAdrenoAbiBoFree boundedFree{bounded.handle};
    CHECK(p.client.freeBo(&boundedFree)==kIOReturnSuccess && !own(0) && native_adreno_chunk_live==live0 &&
          fixture.task_deallocates==gives0+4 && fixture.task_references==refs0+4);
    /* mapped control (no user VM): a client BO outside the named entries takes the physical-mask path of allocate(), a kernel-wired
     * buffer no task is charged for: no call, no refusal counted, nothing to give back */
    NativeAdrenoMemory::setUnmappedUser(false);
    NativeAdrenoAbiBoAllocReply mapped{};
    CHECK(p.client.allocBo(&alloc,&mapped)==kIOReturnSuccess && !p.client.memoryOf(mapped.handle)->unmapped());
    CHECK(calls()==calls0+4 && !own(0) && own(2)==1 && fixture.task_references==refs0+4);   /* the bound's fallback is the +1 call */
    NativeAdrenoAbiBoFree f{mapped.handle};
    CHECK(p.client.freeBo(&f)==kIOReturnSuccess);
    CHECK(p.client.releaseAll(&ringclock,1000)==kIOReturnSuccess && other.releaseAll(&ringclock,1000)==kIOReturnSuccess);
    CHECK(!p.client.liveObjects() && !other.liveObjects() && !own(0) && fixture.task_deallocates==fixture.task_references);
    std::printf("PASS: memory policy A1 (claude/next): %u checks: setOwnership once per client BO entry (its parts too) with the client's "
        "task, the graphics tag and the kernel flag, CHARGING on purgeable entries and never for a kernel object; park, volatile, purge "
        "and resume keep the owner and the charge; a refused call (entry not purgeable) counted with its status, the BO unchanged, no "
        "reference kept; the reference goes back with the BO; the connection's own task through the user client, two connections, the "
        "physical-mask path, the paged row, the chunk bound falling back to the page list the client still charges\n",checks);
    return 0;
}
/* Host doubles (test_userclient's): the page attribute change, the reassert and physical maintenance touch no host page. */
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool)
{return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || op>NativeAdrenoInvalidate)std::abort();
    ++fixture.physical_calls;fixture.physical_bytes+=bytes;return kIOReturnSuccess;
}
