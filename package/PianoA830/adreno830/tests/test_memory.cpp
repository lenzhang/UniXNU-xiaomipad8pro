/* SPDX-License-Identifier: MIT */
/* Real memory-management implementation linked to host-only IOKit doubles.
 * Production CPU/cache assembly is separately cross-built, never run here. */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoPoolBypass.h"
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{CHECK(out);*out={};return fixture.cpu_status;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    CHECK(mapping && bytes && !(((uintptr_t)mapping|bytes)&4095));
    bool owned=false;
    for(auto *d:fixture.live)if((uintptr_t)mapping>=(uintptr_t)d->raw &&
        (uintptr_t)mapping-(uintptr_t)d->raw<=d->bytes &&
        bytes<=d->bytes-((uintptr_t)mapping-(uintptr_t)d->raw))owned=true;
    CHECK(owned);++fixture.cache_calls;fixture.cache_operations.push_back(op);
    return fixture.cache_calls==fixture.cache_fail_call?kIOReturnIOError:kIOReturnSuccess;
}
static void reset()
{CHECK(fixture.live.empty() && fixture.metadata.empty());fixture=MemoryFixture{};}
/* Host fixture teardown only. This is not a production reset/release path. */
static void discardFixtureAfterQuarantine()
{
    while(!fixture.live.empty())fixture.live.back()->release();
    while(!fixture.metadata.empty())fixtureMetadataFree(fixture.metadata.back());
    reset();
}
static unsigned successes()
{
    unsigned profiles=0,outputs[]={32,36,40,42,44,48};
    for(unsigned output:outputs)for(unsigned mode:{Contiguous,Scattered,Paired}) {
        reset();fixture.mode=static_cast<SegmentMode>(mode);NativeAdrenoMemory memory;
        CHECK(memory.allocate(16384,output,mode==Contiguous,16384)==kIOReturnSuccess);
        CHECK(memory.bytes()==16384 && memory.mapping() && memory.descriptor() && !memory.quarantined());
        size_t count=mode==Contiguous?1:mode==Scattered?4:2;
        CHECK(memory.spanCount()==count && fixture.prepared==1 && fixture.segment_calls==4);
        for(size_t i=0;i<16384;++i)CHECK(static_cast<unsigned char *>(memory.mapping())[i]==0);
        uint64_t bytes=0;
        for(size_t i=0;i<count;++i) {
            const auto &span=memory.spans()[i];CHECK(span.offset==bytes);
            CHECK(span.physical==0x30000000+span.offset+(mode==Scattered?span.offset:mode==Paired?(span.offset/8192)*4096:0));
            bytes+=span.bytes;
        }
        CHECK(bytes==16384 && fixture.cache_calls==1 && fixture.cache_operations[0]==NativeAdrenoClean);
        CHECK(memory.holdForDevice()==kIOReturnSuccess && memory.holdForDevice()==kIOReturnSuccess);
        CHECK(memory.deviceReferences()==2 && memory.release()==kIOReturnBusy && !fixture.completed);
        CHECK(memory.publishForDevice(4096,4096,false)==kIOReturnSuccess);
        CHECK(fixture.cache_operations.back()==NativeAdrenoClean);
        CHECK(memory.publishForDevice(0,16384,true)==kIOReturnSuccess);
        CHECK(fixture.cache_operations.back()==NativeAdrenoCleanInvalidate);
        CHECK(memory.acquireDeviceWrites(0,16384)==kIOReturnSuccess);
        CHECK(fixture.cache_operations.back()==NativeAdrenoInvalidate);
        CHECK(memory.retireAfterQuiescence()==kIOReturnSuccess);
        CHECK(memory.release()==kIOReturnBusy && !fixture.completed);
        CHECK(memory.retireAfterQuiescence()==kIOReturnSuccess && !memory.deviceReferences());
        CHECK(memory.retireAfterQuiescence()==kIOReturnBadArgument);
        CHECK(memory.release()==kIOReturnSuccess && !memory.bytes() && !memory.descriptor() && !memory.spans());
        CHECK(fixture.completed==1 && fixture.released==1 && fixture.live.empty());
        CHECK(memory.release()==kIOReturnSuccess && memory.holdForDevice()==kIOReturnNotReady);++profiles;
    }
    return profiles;
}
static unsigned failures()
{
    unsigned controls=0;
    for(unsigned failure=0;failure<12;++failure) {
        reset();NativeAdrenoMemory memory;IOReturn expected=kIOReturnUnsupported;
        if(failure==0) {fixture.allocation_fail=true;expected=kIOReturnNoMemory;}
        if(failure==1) {fixture.prepare_fail=true;expected=kIOReturnIOError;}
        if(failure==2)fixture.null_mapping=true;
        if(failure==3)fixture.unaligned_mapping=true;
        if(failure==4)fixture.wrong_length=true;
        if(failure==5) {fixture.metadata_fail=true;expected=kIOReturnNoMemory;}
        if(failure>=6 && failure<=9)fixture.mode=static_cast<SegmentMode>(ZeroPhysical+(failure-6));
        if(failure==10)fixture.mode=Scattered;
        if(failure==11) {fixture.cache_fail_call=1;expected=kIOReturnIOError;}
        CHECK(memory.allocate(16384,32,true,16384)==expected);
        CHECK(!memory.descriptor() && !memory.spans() && !memory.quarantined() && fixture.live.empty());
        CHECK(fixture.released==fixture.created);
        CHECK(fixture.completed==(failure<2?0:1));++controls;
    }
    for(unsigned cleanup_failure=0;cleanup_failure<3;++cleanup_failure) {
        reset();NativeAdrenoMemory memory;
        if(cleanup_failure==1)fixture.mode=ZeroPhysical;
        if(cleanup_failure==2)fixture.cache_fail_call=1;
        fixture.complete_fail=true;
        IOReturn allocated=memory.allocate(16384,32,false,16384);
        if(!cleanup_failure) {
            CHECK(allocated==kIOReturnSuccess);
            CHECK(memory.release()==kIOReturnIOError);
        } else CHECK(allocated==(cleanup_failure==1?kIOReturnUnsupported:kIOReturnIOError));
        CHECK(memory.quarantined() && memory.descriptor() && memory.bytes()==16384);
        unsigned completed=fixture.completed;
        CHECK(memory.release()==kIOReturnBusy && fixture.completed==completed && !fixture.released);
        CHECK(memory.holdForDevice()==kIOReturnNotReady);
        CHECK(memory.publishForDevice(0,4096,false)==kIOReturnNotReady);
        discardFixtureAfterQuarantine();++controls;
    }
    reset();NativeAdrenoMemory memory;
    CHECK(memory.allocate(16384,32,false,16384)==kIOReturnSuccess);
    CHECK(memory.holdForDevice()==kIOReturnSuccess);memory.quarantine();
    CHECK(memory.retireAfterQuiescence()==kIOReturnNotReady && memory.deviceReferences()==1);
    CHECK(memory.release()==kIOReturnBusy && !fixture.completed && !fixture.released);
    CHECK(memory.acquireDeviceWrites(0,4096)==kIOReturnNotReady);
    discardFixtureAfterQuarantine();++controls;
    return controls;
}
static unsigned arguments()
{
    reset();NativeAdrenoMemory memory;unsigned controls=0;
    CHECK(memory.allocate(0,32,false,16384)==kIOReturnBadArgument);++controls;
    CHECK(memory.allocate(4097,32,false,16384)==kIOReturnBadArgument);++controls;
    CHECK(memory.allocate(4096,33,false,16384)==kIOReturnBadArgument);++controls;
    CHECK(memory.allocate(4096,32,false,0)==kIOReturnBadArgument);++controls;
    CHECK(memory.allocate(4096,32,false,size_t(NativeAdrenoMemoryMaxBytes)+1)==kIOReturnBadArgument);++controls;   /* UniXNU-piano */
    CHECK(memory.allocate(16384,32,false,4096)==kIOReturnNoResources);++controls;
    CHECK(!fixture.created && !fixture.cache_calls);
    fixture.cpu_status=kIOReturnUnsupported;
    CHECK(memory.allocate(4096,32,false,4096)==kIOReturnUnsupported);++controls;
    CHECK(!fixture.created);fixture.cpu_status=kIOReturnSuccess;
    CHECK(memory.allocate(16384,32,false,16384)==kIOReturnSuccess);
    CHECK(memory.allocate(16384,32,false,16384)==kIOReturnBusy);++controls;
    for(auto range:std::vector<std::pair<size_t,size_t>>{{0,0},{1,4096},{0,4097},{16384,4096},{SIZE_MAX-4095,4096},{4096,SIZE_MAX-4095}}) {
        CHECK(memory.publishForDevice(range.first,range.second,false)==kIOReturnBadArgument);
        CHECK(memory.acquireDeviceWrites(range.first,range.second)==kIOReturnBadArgument);controls+=2;
    }
    CHECK(fixture.cache_calls==1);CHECK(memory.release()==kIOReturnSuccess);
    return controls;
}
/* M9: the scanout of the display hand-off as a BO from the presenter's device memory (no wiring, no kernel mapping, no CPU
 * maintenance), and the live-import count of the MEM row. */
static unsigned scanoutImports()
{
    reset();unsigned controls=0;
    IOMemoryDescriptor *scanout=IOMemoryDescriptor::withAddressRange(0x10000000,8*4096,kIODirectionInOut|kIOMemoryMapperNone,
        reinterpret_cast<task_t>(2));
    CHECK(scanout);
    const uint64_t base=scanout->physical_base;
    NativeAdrenoMemory memory;
    uint32_t pool=9,used=9,imports=9;
    NativeAdrenoMemory::usage(&pool,&used,&imports);CHECK(!pool && !used && !imports);
    CHECK(memory.importDevice(scanout,4096,4*4096)==kIOReturnSuccess);
    CHECK(memory.scanout() && memory.backed() && !memory.imported() && !memory.mapping() && memory.bytes()==4*4096);
    CHECK(memory.spanCount()==4 && fixture.prepared==0);   /* the fixture's pages are two apart: one span each; nothing wired */
    for(size_t i=0;i<4;++i)CHECK(memory.spans()[i].offset==i*4096 && memory.spans()[i].physical==base+2*(4096+i*4096));
    NativeAdrenoMemory::usage(nullptr,nullptr,&imports);CHECK(imports==1);
    const unsigned calls=fixture.cache_calls,physical=fixture.physical_calls;
    CHECK(memory.publishForDevice(0,4*4096,true)==kIOReturnSuccess && memory.acquireDeviceWrites(0,4096)==kIOReturnSuccess);
    CHECK(fixture.cache_calls==calls && fixture.physical_calls==physical);++controls;
    CHECK(memory.makeWriteCombined()==kIOReturnNotReady && memory.importDevice(scanout,0,4096)==kIOReturnBusy);controls+=2;
    CHECK(memory.holdForDevice()==kIOReturnSuccess && memory.release()==kIOReturnBusy);
    CHECK(memory.retireAfterQuiescence()==kIOReturnSuccess && memory.release()==kIOReturnSuccess && !memory.scanout());++controls;
    NativeAdrenoMemory::usage(nullptr,nullptr,&imports);CHECK(imports==0);
    NativeAdrenoMemory refused;
    CHECK(refused.importDevice(nullptr,0,4096)==kIOReturnBadArgument);
    CHECK(refused.importDevice(scanout,1,4096)==kIOReturnBadArgument);
    CHECK(refused.importDevice(scanout,0,0)==kIOReturnBadArgument);
    CHECK(refused.importDevice(scanout,0,4097)==kIOReturnBadArgument);
    CHECK(refused.importDevice(scanout,4*4096,5*4096)==kIOReturnBadArgument);   /* past the descriptor */
    controls+=5;
    fixture.metadata_fail=true;
    CHECK(refused.importDevice(scanout,0,4096)==kIOReturnNoMemory && !refused.backed());++controls;
    fixture.metadata_fail=false;
    /* A task import counts as a live import until it is released. */
    NativeAdrenoMemory task;
    CHECK(task.importTask(reinterpret_cast<void *>(2),0x20000000,4096,36,4096)==kIOReturnSuccess);
    NativeAdrenoMemory::usage(nullptr,nullptr,&imports);CHECK(imports==1);
    CHECK(task.release()==kIOReturnSuccess);
    NativeAdrenoMemory::usage(nullptr,nullptr,&imports);CHECK(imports==0);++controls;
    scanout->release();
    CHECK(!fixture.imports_live);
    return controls;
}
struct RunModel {
    size_t line=64;
    unsigned pins=0,unpins=0,barriers=0,runBarriers=0,lines=0,longest=0,inRun=0;
    bool pinned=false;
    std::vector<uintptr_t> seen;
    void pin() {CHECK(!pinned);pinned=true;++pins;inRun=0;runBarriers=0;}
    void unpin() {CHECK(pinned);pinned=false;++unpins;if(inRun>longest)longest=inRun;}
    size_t lineBytes() {CHECK(pinned);return line;}
    void barrier() {CHECK(pinned);++barriers;++runBarriers;}
    void maintain(uintptr_t address) {CHECK(pinned && runBarriers==1);seen.push_back(address);++lines;++inRun;}
};
static unsigned maintenanceRuns()
{
    unsigned controls=0;
    const size_t run=NativeAdrenoMaintainRunBytes;
    CHECK(run==64*4096);
    const struct {size_t bytes,run,line;unsigned runs;} cases[]={
        {4096,run,64,1},{run,run,64,1},{run+4096,run,64,2},{2*run,run,64,2},{1024*4096,run,64,16},{1024*4096+4096,run,64,17},
        {1024*4096,run,4096,16},{1024*4096,run,4,16},{1024*4096,1024*4096,64,1},{8192,4096,128,2}};
    for(const auto &c:cases) {
        RunModel model;model.line=c.line;
        const uintptr_t base=0x40000000;
        CHECK(NativeAdrenoMaintainRuns(base,c.bytes,c.run,model)==kIOReturnSuccess);
        CHECK(model.pins==c.runs && model.unpins==c.runs && model.barriers==2*c.runs && !model.pinned);
        CHECK(model.lines==c.bytes/c.line && model.longest<=c.run/c.line);
        for(size_t i=0;i<model.seen.size();++i)CHECK(model.seen[i]==base+i*c.line);
        ++controls;
    }
    /* A line above a page: refused with the CPU unpinned, no barrier, no line. */
    RunModel refused;refused.line=8192;
    CHECK(NativeAdrenoMaintainRuns(0x40000000,8192,run,refused)==kIOReturnUnsupported);
    CHECK(refused.pins==1 && refused.unpins==1 && !refused.barriers && !refused.lines);++controls;
    return controls;
}
/* VM zero-fill and VM-owned cache are simulated; real cache/DMA is a tablet gate. */
static void unmappedBacking()
{
    for(bool wc:{false,true}) {
        reset();fixture.mode=Scattered;
        NativeAdrenoMemory memory;
        const auto before=NativeAdrenoMemory::backingTotals();
        CHECK(memory.allocateUser(16384,36,16384,wc)==kIOReturnSuccess);
        CHECK(memory.unmapped() && !memory.mapping() && memory.spanCount()==4);
        CHECK(memory.writeCombined()==wc && fixture.prepared==1);
        auto *view=memory.retainVmCpuDescriptor();
        CHECK(view && view->vm_object && view->write_combined==wc && view->references==2);
        for(size_t i=0;i<16384;++i)CHECK(static_cast<unsigned char *>(view->raw)[i]==0);
        static_cast<unsigned char *>(view->raw)[4096]=0x5a;
        CHECK(memory.holdForDevice()==kIOReturnSuccess && memory.release()==kIOReturnBusy);
        CHECK(memory.publishForDevice(0,16384,true)==kIOReturnSuccess);
        CHECK(memory.acquireDeviceWrites(0,16384)==kIOReturnSuccess);
        CHECK(fixture.cache_calls==0); /* no mapping_ access, no physical-aperture stores */
        CHECK(memory.retireAfterQuiescence()==kIOReturnSuccess);
        view->release();
        CHECK(memory.release()==kIOReturnSuccess && memory.release()==kIOReturnSuccess);
        CHECK(!memory.retainVmCpuDescriptor() && fixture.live.empty());
        const auto after=NativeAdrenoMemory::backingTotals();
        CHECK(after.unmapped==before.unmapped && after.mapped==before.mapped && after.allocs==before.allocs+1 && after.frees==before.frees+1);
    }
    for(unsigned fail=0;fail<5;++fail) {
        reset();NativeAdrenoMemory memory;
        if(fail==0)fixture.allocation_fail=true;
        if(fail==1)fixture.prepare_fail=true;
        if(fail==2)fixture.metadata_fail=true;
        if(fail==3)fixture.mode=HighPhysical;
        if(fail==4)fixture.wrong_length=true;
        CHECK(memory.allocateUser(16384,32,16384,true)!=kIOReturnSuccess);
        const auto failure=memory.lastFailure();
        const char *stages[]={"vm-descriptor-create","prepare","span-metadata","physical-spans","layout"};
        CHECK(!std::strcmp(failure.stage,stages[fail]) && failure.status);
        CHECK(fixture.live.empty() && fixture.metadata.empty());
    }
    reset();NativeAdrenoMemory memory;
    CHECK(memory.allocateUser(4096,36,4096,true)==kIOReturnSuccess);
    fixture.complete_fail=true;
    CHECK(memory.release()==kIOReturnIOError && memory.quarantined() && memory.backed());
    CHECK(!memory.retainVmCpuDescriptor() && memory.release()==kIOReturnBusy);
    discardFixtureAfterQuarantine();
    std::puts("PASS: unmapped VM backing: zero fill, retained CPU view, cache policy, device lifetime, double release, five failure stages, quarantine");
}
/* A cleanup or another import must not rewrite the failed object's diagnostic. */
static void importFailureStages()
{
    for(unsigned fail=0;fail<3;++fail) {
        reset();NativeAdrenoMemory memory;
        if(fail==0)fixture.allocation_fail=true;
        if(fail==1)fixture.prepare_fail=true;
        if(fail==2)fixture.metadata_fail=true;
        const IOReturn status=memory.importTask(reinterpret_cast<void *>(2),0x200000,8192,36,8192);
        CHECK(status!=kIOReturnSuccess);
        const auto failure=memory.lastFailure();
        const char *stages[]={"import-descriptor-create","import-prepare","import-span-metadata"};
        CHECK(!std::strcmp(failure.stage,stages[fail]) && failure.status==status);
        CHECK(!fixture.imports_live && fixture.metadata.empty());
        CHECK(memory.release()==kIOReturnSuccess);
        CHECK(!std::strcmp(memory.lastFailure().stage,stages[fail]));
        fixture.allocation_fail=fixture.prepare_fail=fixture.metadata_fail=false;
        NativeAdrenoMemory other;
        CHECK(other.importTask(reinterpret_cast<void *>(2),0x300000,4096,36,4096)==kIOReturnSuccess);
        CHECK(!other.lastFailure().status && !std::strcmp(other.lastFailure().stage,"none"));
        CHECK(!std::strcmp(memory.lastFailure().stage,stages[fail]));
        CHECK(other.release()==kIOReturnSuccess);
    }
    std::puts("PASS: per-object import failure stages survive cleanup and a later successful import");
}

static void physicalBatchDispatch()
{
    reset();
    NativeAdrenoMemory memory;
    constexpr size_t page=4096;
    constexpr size_t bytes=70*page;
    CHECK(memory.importTask(reinterpret_cast<void *>(2),0x200000,bytes,36,bytes)==kIOReturnSuccess);
    CHECK(memory.spanCount()==70 && !NativeAdrenoMemory::physicalSpanMaintenanceEnabled());
    CHECK(memory.publishForDevice(page,bytes-2*page,false)==kIOReturnSuccess);
    CHECK(fixture.physical_calls==68 && fixture.physical_bytes==bytes-2*page);
    const auto batch=[](const NativeAdrenoPhysicalSpan *spans,size_t count,size_t offset,size_t length,
                         NativeAdrenoCacheOperation op) -> IOReturn {
        CHECK(count==70 && spans[0].offset==0 && spans[69].offset==69*page);
        CHECK(offset==page && length==bytes-2*page && op==NativeAdrenoCleanInvalidate);
        ++fixture.physical_calls;
        fixture.physical_bytes+=length;
        return kIOReturnUnsupported;   /* the caller must propagate the batch's failure */
    };
    NativeAdrenoMemory::setPhysicalSpanMaintenance(batch);
    CHECK(memory.acquireDeviceWrites(page,bytes-2*page)==kIOReturnUnsupported);
    CHECK(NativeAdrenoMemory::physicalSpanMaintenanceEnabled() && fixture.physical_calls==69);
    NativeAdrenoMemory::setPhysicalSpanMaintenance(nullptr);
    CHECK(memory.acquireDeviceWrites(page,bytes-2*page)==kIOReturnSuccess);
    CHECK(!NativeAdrenoMemory::physicalSpanMaintenanceEnabled() && fixture.physical_calls==137);
    CHECK(fixture.physical_bytes==3*(bytes-2*page) && memory.release()==kIOReturnSuccess);
    std::puts("PASS: scattered import uses legacy physical calls at default and after rollback, and propagates a batch failure when enabled");
}

static void pageableLifecycle()
{
    reset();
    const auto before=NativeAdrenoMemory::backingTotals();
    constexpr size_t bytes=8192;
    NativeAdrenoMemory memory;
    CHECK(memory.allocateUser(bytes,36,bytes,true)==kIOReturnSuccess);
    auto *descriptor=memory.retainVmCpuDescriptor();
    CHECK(descriptor && fixture.prepared==1 && !fixture.completed);
    static_cast<uint8_t *>(descriptor->raw)[4096]=0x51;
    descriptor->release();
    CHECK(memory.displayLease().begin());
    CHECK(memory.park()==kIOReturnBusy && !fixture.completed);
    memory.displayLease().end();
    CHECK(memory.holdForDevice()==kIOReturnSuccess);
    CHECK(memory.park()==kIOReturnBusy && !fixture.completed);
    CHECK(memory.retireAfterQuiescence()==kIOReturnSuccess);
    CHECK(memory.park()==kIOReturnSuccess && memory.parked() && !memory.spanCount());
    CHECK(fixture.completed==1 && !fixture.released && !memory.retainVmCpuDescriptor());
    {   /* machdep.piano_gpu_paged's first row (the RAM-boot checklist's Q9) names the three counters in this order, from the same totals. */
        const auto t=NativeAdrenoMemory::backingTotals();
        char row[NativeAdrenoP0bLineBytes],want[NativeAdrenoP0bLineBytes];
        std::snprintf(want,sizeof want,"owned-parked=%llu owned-volatile=%llu purged=%llu",(unsigned long long)t.parked,
            (unsigned long long)t.volatile_bytes,(unsigned long long)t.purged);
        CHECK(t.parked==before.parked+bytes && NativeAdrenoBackingLine(0,row,sizeof row)>0 &&
              !std::strncmp(row,want,std::strlen(want)) && std::strstr(row," owned-unmapped=") && std::strstr(row," owned-mapped="));
    }
    descriptor->physical_base+=0x100000;
    CHECK(memory.resume(36)==kIOReturnSuccess && fixture.prepared==2 && fixture.completed==1);
    CHECK(memory.spans()[0].physical==descriptor->physical_base);
    CHECK(static_cast<uint8_t *>(descriptor->raw)[4096]==0x51);

    CHECK(memory.park()==kIOReturnSuccess);
    uint32_t previous=0;
    CHECK(memory.setPurgeable(NativeAdrenoPurgeableVolatile,&previous)==kIOReturnSuccess &&
          previous==NativeAdrenoPurgeableNonVolatile);
    CHECK(memory.resume(36)==kIOReturnNotReady && fixture.prepared==2);
    CHECK(memory.setPurgeable(NativeAdrenoPurgeableNonVolatile,&previous)==kIOReturnSuccess &&
          previous==NativeAdrenoPurgeableVolatile);
    CHECK(memory.setPurgeable(NativeAdrenoPurgeableVolatile,&previous)==kIOReturnSuccess);
    unsigned prior=0;
    CHECK(descriptor->setPurgeable(kIOMemoryPurgeableEmpty,&prior)==kIOReturnSuccess); // VM pressure
    CHECK(memory.setPurgeable(NativeAdrenoPurgeableKeepCurrent,&previous)==kIOReturnSuccess &&
          previous==NativeAdrenoPurgeableEmpty);
    CHECK(memory.setPurgeable(NativeAdrenoPurgeableNonVolatile,&previous)==kIOReturnSuccess &&
          previous==NativeAdrenoPurgeableEmpty);
    CHECK(memory.resume(36)==kIOReturnSuccess && fixture.prepared==3 && fixture.completed==2);
    CHECK(static_cast<uint8_t *>(descriptor->raw)[4096]==0);
    CHECK(memory.release()==kIOReturnSuccess && fixture.completed==3 && fixture.released==1);
    const auto after=NativeAdrenoMemory::backingTotals();
    CHECK(after.parked==before.parked && after.volatile_bytes==before.volatile_bytes && after.purged==before.purged+bytes);

    NativeAdrenoMemory failed;
    CHECK(failed.allocateUser(bytes,36,bytes,true)==kIOReturnSuccess);
    fixture.complete_fail=true;
    CHECK(failed.park()==kIOReturnIOError && failed.quarantined());
    CHECK(failed.resume(36)==kIOReturnNotReady && failed.release()==kIOReturnBusy);
    CHECK(fixture.completed==4 && fixture.released==1);
    fixture.complete_fail=false;
    discardFixtureAfterQuarantine();
    NativeAdrenoMemory failedPurge;
    CHECK(failedPurge.allocateUser(bytes,36,bytes,true)==kIOReturnSuccess && !failedPurge.park());
    fixture.purgeable_fail=true;
    CHECK(failedPurge.setPurgeable(NativeAdrenoPurgeableVolatile,&previous)==kIOReturnIOError && failedPurge.quarantined());
    CHECK(failedPurge.resume(36)==kIOReturnNotReady && failedPurge.release()==kIOReturnBusy);
    CHECK(fixture.prepared==1 && fixture.completed==1 && fixture.released==0);
    discardFixtureAfterQuarantine();
    std::puts("PASS: pageable BO park, relocated resume, display and device holds, volatile discard, complete and purge quarantine, the "
        "piano_gpu_paged counters row");
}

int main()
{
    pageableLifecycle();unmappedBacking();importFailureStages();physicalBatchDispatch();
    auto profiles=successes(),failure_controls=failures(),argument_controls=arguments();reset();
    const unsigned scanout=scanoutImports(),runs=maintenanceRuns();
    std::printf("PASS: %u scanout/device-import controls and %u cache maintenance run controls\n",scanout,runs);
    std::printf("PASS: %u allocation profiles, %u allocation/cache/lifetime failure controls, %u argument/CPU refusal controls\n",profiles,failure_controls,argument_controls);
    std::puts("Host IOKit doubles only; no real kernel allocation, physical provenance, cache/DMA, SMMU, GPU or fence qualification");
}
/* Physical-page maintenance (imported BOs): record it; no host page is touched. */
/* Host double: the page attribute change of user BOs has no host equivalent (no host page is touched). */
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool){return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || op>NativeAdrenoInvalidate)std::abort();
    ++fixture.physical_calls;fixture.physical_bytes+=bytes;return kIOReturnSuccess;
}
