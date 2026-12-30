/* SPDX-License-Identifier: MIT */
/* Real memory-management implementation linked to host-only IOKit doubles.
 * Production CPU/cache assembly is separately cross-built, never run here. */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoPoolBypass.h"
#include <atomic>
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
{CHECK(fixture.live.empty() && fixture.import_descriptors.empty() && fixture.metadata.empty());fixture=MemoryFixture{};}
/* Host fixture teardown only. This is not a production reset/release path. */
static void discardFixtureAfterQuarantine()
{
    while(!fixture.live.empty())fixture.live.back()->release();
    while(!fixture.import_descriptors.empty())fixture.import_descriptors.back()->release();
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

/* UniXNU-piano (perf lane B2b): a Direct BO backed by contiguous 64 KiB chunks. Each chunk is one 64 KiB span (two chunks the
 * system gave adjacently merge into a longer run, which is what the SMMU's leaf hint needs); the CPU view is the chunks'
 * IOMultiMemoryDescriptor, cache maintenance goes by physical spans, memory policy A1 charges nothing (kernel-wired, no named
 * entry), the BO is neither parkable nor purgeable (complete() of a contiguous buffer gives no pages back), and a chunk the system
 * cannot give falls back to the page list - never a refusal. */
static uint64_t chunksAdjacent=0;
static void seeChunkRequest(unsigned,size_t) {if(fixture.created && chunksAdjacent)fixture.next_physical=chunksAdjacent;}
static void seeChunkMetadata(unsigned,size_t) {if(fixture.created==1)fixture.metadata_fail=true;}
/* A quarantined chunked BO still holds its CPU view's reference on every chunk: one goes only after both releases. */
static void discardChunksAfterQuarantine(const NativeAdrenoMemory &memory)
{
    const_cast<IOMultiMemoryDescriptor *>(memory.partsView())->release();
    CHECK(!fixture.multi_live);
    while(!fixture.live.empty())fixture.live.back()->release();
    while(!fixture.metadata.empty())fixtureMetadataFree(fixture.metadata.back());
    reset();
}
static unsigned chunkedBacking()
{
    unsigned controls=0;
    constexpr size_t chunk=size_t(64)<<10;
    reset();
    const uint64_t first=fixture.next_physical;   /* the double's next physical: 64 KiB aligned, and it advances by 64 KiB units */
    CHECK(!(first&(chunk-1)) && NativeAdrenoChunkBytes==chunk);
    const uint64_t bos=native_adreno_chunk_stats[0],counted=native_adreno_chunk_stats[1],
        unaligned=native_adreno_chunk_stats[2],fellback=native_adreno_chunk_stats[3];
    CHECK(NativeAdrenoMemory::chunkedUser());
    NativeAdrenoMemory memory;
    const auto before=NativeAdrenoMemory::backingTotals();
    CHECK(memory.allocateChunked(chunk,36,chunk,false)==kIOReturnSuccess);
    CHECK(memory.chunked() && memory.chunkCount()==1 && memory.bytes()==chunk && memory.backed() && !memory.quarantined());
    CHECK(memory.unmapped() && !memory.mapping() && !memory.descriptor() && !memory.retainVmCpuDescriptor());
    CHECK(memory.spanCount()==1 && memory.spans()[0].offset==0 && memory.spans()[0].bytes==chunk &&
          memory.spans()[0].physical==first);
    CHECK(fixture.created==1 && fixture.prepared==1 && !fixture.completed && fixture.ownership.empty());
    CHECK(fixture.physical_calls==1 && fixture.physical_bytes==chunk && fixture.cache_calls==0);   /* one 64 KiB span, cleaned once */
    CHECK(native_adreno_chunk_stats[0]==bos+1 && native_adreno_chunk_stats[1]==counted+1 &&
          native_adreno_chunk_stats[2]==unaligned && native_adreno_chunk_stats[3]==fellback);
    const auto *view=memory.partsView();
    CHECK(view && view->getLength()==chunk && view->references==1 && view->parts.size()==1);
    for(size_t i=0;i<chunk;++i)CHECK(static_cast<unsigned char *>(view->parts[0]->raw)[i]==0);
    CHECK(memory.holdForDevice()==kIOReturnSuccess && memory.deviceReferences()==1);
    CHECK(!memory.parkable() && memory.park()==kIOReturnBusy && !fixture.completed);
    uint32_t previous=0;
    CHECK(memory.setPurgeable(NativeAdrenoPurgeableVolatile,&previous)==kIOReturnUnsupported);
    CHECK(memory.publishForDevice(0,chunk,true)==kIOReturnSuccess && fixture.physical_bytes==2*chunk);
    CHECK(memory.acquireDeviceWrites(0,chunk)==kIOReturnSuccess && fixture.physical_bytes==3*chunk);
    CHECK(memory.retireAfterQuiescence()==kIOReturnSuccess && memory.deviceReferences()==0);
    CHECK(memory.release()==kIOReturnSuccess && !memory.bytes() && !memory.backed() && !memory.chunked() && !memory.partsView());
    CHECK(fixture.completed==1 && fixture.released==1 && fixture.live.empty() && fixture.metadata.empty());
    const auto after=NativeAdrenoMemory::backingTotals();
    CHECK(after.unmapped==before.unmapped && after.mapped==before.mapped && after.allocs==before.allocs+1 && after.frees==before.frees+1);
    ++controls;
    /* Two chunks the fixture puts 128 KiB apart: one span each, the whole BO one run per chunk, 2 physical calls for 32 pages. */
    reset();
    NativeAdrenoMemory two;
    CHECK(two.allocateChunked(2*chunk,36,2*chunk,false)==kIOReturnSuccess);
    CHECK(two.chunkCount()==2 && two.spanCount()==2 && two.bytes()==2*chunk);
    for(size_t i=0;i<2;++i) {
        CHECK(two.spans()[i].offset==i*chunk && two.spans()[i].bytes==chunk && two.spans()[i].physical==first+i*(2*chunk+0x10000));
    }
    CHECK(two.partsView() && two.partsView()->getLength()==2*chunk && two.partsView()->parts.size()==2);
    CHECK(fixture.prepared==2 && fixture.physical_calls==2 && fixture.physical_bytes==2*chunk);   /* one call per 64 KiB span */
    CHECK(native_adreno_chunk_stats[0]==bos+2 && native_adreno_chunk_stats[1]==counted+3 && native_adreno_chunk_stats[2]==unaligned);
    CHECK(two.publishForDevice(0,2*chunk,true)==kIOReturnSuccess && fixture.physical_calls==4 && fixture.physical_bytes==4*chunk);
    CHECK(two.release()==kIOReturnSuccess && fixture.completed==2 && fixture.released==2 && fixture.live.empty());
    ++controls;
    /* The buddy allocator handing out the two chunks adjacently: the spans merge into one 128 KiB run. */
    reset();
    NativeAdrenoMemory merged;
    chunksAdjacent=first+chunk;fixture.allocation_hook=seeChunkRequest;
    CHECK(merged.allocateChunked(2*chunk,36,2*chunk,true)==kIOReturnSuccess);
    fixture.allocation_hook=nullptr;chunksAdjacent=0;
    CHECK(merged.spanCount()==1 && merged.spans()[0].bytes==2*chunk && merged.spans()[0].physical==first);
    CHECK(merged.writeCombined() && fixture.physical_calls==0 && fixture.cache_calls==0);   /* write-combined: no maintenance */
    CHECK(merged.makeWriteCombined()==kIOReturnSuccess);   /* the attribute was chosen before prepare(), as for a named entry */
    CHECK(merged.release()==kIOReturnSuccess && fixture.completed==2 && fixture.released==2 && fixture.metadata.empty());
    ++controls;
    /* A chunk whose physical start is not 64 KiB aligned is still contiguous: the leaf run stays unhinted (a fallback, counted),
     * and the tail below 64 KiB is never counted. */
    reset();
    fixture.next_physical=first+4096;
    NativeAdrenoMemory off;
    CHECK(off.allocateChunked(chunk+chunk+chunk/2,36,chunk+chunk+chunk/2,false)==kIOReturnSuccess);
    CHECK(off.chunkCount()==3 && off.spanCount()==3 && off.spans()[2].bytes==chunk/2 &&
          native_adreno_chunk_stats[2]==unaligned+2);
    CHECK(off.spans()[0].physical==first+4096 && off.spans()[0].bytes==chunk);
    CHECK(off.release()==kIOReturnSuccess && fixture.completed==3 && fixture.released==3);
    ++controls;
    /* A fragmented system that cannot give a 64 KiB contiguous block: every chunk is refused, the BO is given back, and the caller
     * falls back to the page list (the client's allocateUser path) with no new refusal branch. */
    reset();
    fixture.contiguous_limit=chunk/2;fixture.mode=Scattered;
    NativeAdrenoMemory fallen;
    CHECK(fallen.allocateChunked(2*chunk,36,2*chunk,false)==kIOReturnNoMemory);
    CHECK(!std::strcmp(fallen.lastFailure().stage,"chunks") && !fallen.backed() && !fallen.chunked() && !fallen.quarantined());
    CHECK(!fixture.created && fixture.live.empty() && fixture.metadata.empty() && fixture.released==fixture.created);
    CHECK(fallen.allocateUser(2*chunk,36,2*chunk,false)==kIOReturnSuccess && !fallen.chunked() && fallen.spanCount()==32);
    CHECK(fallen.release()==kIOReturnSuccess && fixture.completed==1 && fixture.released==1);
    ++controls;
    /* Below 64 KiB nothing is chunked; the request's own arguments are refused before any allocation. */
    reset();
    NativeAdrenoMemory refused;
    for(auto bad:std::vector<std::pair<size_t,unsigned>>{{0,36},{4095,36},{4096,36},{chunk,33},{chunk,0}})
        CHECK(refused.allocateChunked(bad.first,bad.second,chunk,false)==kIOReturnBadArgument);
    CHECK(refused.allocateChunked(chunk,36,4096,false)==kIOReturnBadArgument);   /* over the budget */
    CHECK(refused.allocateChunked(chunk,36,size_t(NativeAdrenoMemoryMaxBytes)+1,false)==kIOReturnBadArgument);
    CHECK(!fixture.created && fixture.metadata.empty() && !refused.backed());
    CHECK(refused.allocateChunked(chunk,36,chunk,false)==kIOReturnSuccess);
    CHECK(refused.allocateChunked(chunk,36,chunk,false)==kIOReturnBusy && refused.allocate(chunk,36,true,chunk)==kIOReturnBusy);
    CHECK(refused.release()==kIOReturnSuccess);
    NativeAdrenoMemory::setChunkedUser(false);
    CHECK(!NativeAdrenoMemory::chunkedUser());
    NativeAdrenoMemory::setChunkedUser(true);
    CHECK(NativeAdrenoMemory::chunkedUser());
    controls+=8;
    /* Every stage that can fail gives the whole BO back: prepared chunks are completed before they go, and a failing complete
     * leaves them quarantined and retained. */
    for(unsigned fail=0;fail<4;++fail) {
        reset();NativeAdrenoMemory memory;
        if(fail==0)fixture.allocation_fail=true;
        if(fail==1)fixture.prepare_fail=true;
        if(fail==2)fixture.allocation_hook=seeChunkMetadata;   /* the chunks are wired, the span array is what cannot be had */
        if(fail==3)fixture.mode=Scattered;
        const IOReturn status=memory.allocateChunked(2*chunk,36,2*chunk,false);
        CHECK(status!=kIOReturnSuccess);
        const auto failure=memory.lastFailure();
        const char *stages[]={"chunks","prepare","span-metadata","physical-spans"};
        CHECK(!std::strcmp(failure.stage,stages[fail]) && failure.status==status);
        CHECK(!memory.quarantined() && !memory.backed() && fixture.released==fixture.created);
        CHECK(fixture.completed==(fail<2?0:2) && fixture.metadata.empty());
        fixture.allocation_hook=nullptr;
        ++controls;
    }
    reset();
    NativeAdrenoMemory stuck;
    CHECK(stuck.allocateChunked(2*chunk,36,2*chunk,false)==kIOReturnSuccess);
    fixture.complete_fail=true;
    CHECK(stuck.release()==kIOReturnIOError && stuck.quarantined() && stuck.backed() && stuck.bytes()==2*chunk);
    CHECK(fixture.completed==1 && !fixture.released && stuck.release()==kIOReturnBusy);
    CHECK(stuck.holdForDevice()==kIOReturnNotReady && stuck.publishForDevice(0,chunk,false)==kIOReturnNotReady);
    fixture.complete_fail=false;
    discardChunksAfterQuarantine(stuck);
    controls+=2;
    /* The bound (review P1): the live counter is what bounds kernel-wired bytes no ledger, footprint or jetsam can see, and a BO it
     * turns away goes to the page list (which memory policy A1 does charge) instead of being refused. */
    reset();
    const uint64_t live=native_adreno_chunk_live;   /* the quarantined BO above left its chunks wired and counted */
    const uint64_t turned=native_adreno_chunk_stats[4];
    CHECK(NativeAdrenoChunkBudgetBytes>=4*NativeAdrenoChunkMaxBoBytes);
    NativeAdrenoMemory held;
    CHECK(held.allocateChunked(2*chunk,36,2*chunk,false)==kIOReturnSuccess);
    CHECK(native_adreno_chunk_live==live+2*chunk);
    CHECK(held.release()==kIOReturnSuccess && native_adreno_chunk_live==live);   /* the bytes leave the total with the chunks */
    NativeAdrenoMemory again;
    CHECK(again.allocateChunked(2*chunk,36,2*chunk,false)==kIOReturnSuccess && native_adreno_chunk_live==live+2*chunk);
    CHECK(again.release()==kIOReturnSuccess && native_adreno_chunk_live==live);
    controls+=2;
    /* A mixed-size BO beyond the old 32 MiB cutoff. No padding is exposed in the CPU view. */
    reset();
    constexpr size_t largeBytes=17*NativeAdrenoBlockBytes+chunk+4096;
    NativeAdrenoMemory large;
    CHECK(!large.allocateChunked(largeBytes,36,largeBytes,false));
    CHECK(large.chunkCount()==17*NativeAdrenoBlockBytes/chunk+2 && large.partsView()->getLength()==largeBytes &&
          large.partsView()->parts.back()->getLength()==4096 && native_adreno_chunk_live==live+largeBytes);
    CHECK(!large.release() && native_adreno_chunk_live==live && fixture.completed==17*NativeAdrenoBlockBytes/chunk+2 &&
          fixture.released==fixture.completed);
    ++controls;
    /* The system-wide budget: once the live total reaches it the next BO goes to the page list, counted as the bound turning it
     * away; the counter itself is untouched by the page list. */
    reset();
    native_adreno_chunk_live=NativeAdrenoChunkBudgetBytes;
    NativeAdrenoMemory late;
    CHECK(late.allocateChunked(chunk,36,chunk,false)==kIOReturnNoMemory && native_adreno_chunk_stats[4]==turned+1);
    CHECK(!late.backed() && !fixture.created && !std::strcmp(late.lastFailure().stage,"chunks"));
    CHECK(late.allocateUser(chunk,36,chunk,false)==kIOReturnSuccess && !late.chunked() &&
          native_adreno_chunk_live==NativeAdrenoChunkBudgetBytes);
    CHECK(late.release()==kIOReturnSuccess);
    native_adreno_chunk_live=live;
    /* The bound counts live bytes, not BOs: a second BO fits while the budget has room, and the last 64 KiB is taken at equality. */
    NativeAdrenoMemory fill;
    CHECK(fill.allocateChunked(largeBytes,36,largeBytes,false)==kIOReturnSuccess &&
          native_adreno_chunk_live==live+largeBytes);
    CHECK(fill.allocateChunked(chunk,36,chunk,false)==kIOReturnBusy);   /* the same object cannot take a second backing */
    NativeAdrenoMemory second;
    CHECK(second.allocateChunked(chunk,36,chunk,false)==kIOReturnSuccess &&
          native_adreno_chunk_live==live+largeBytes+chunk);   /* still inside the budget */
    CHECK(second.release()==kIOReturnSuccess && native_adreno_chunk_live==live+largeBytes);
    CHECK(fill.release()==kIOReturnSuccess && native_adreno_chunk_live==live);
    /* The edge of the budget: the last 64 KiB is taken at equality, the next chunk is the bound turning it away. */
    reset();
    native_adreno_chunk_live=NativeAdrenoChunkBudgetBytes-chunk;
    NativeAdrenoMemory full;
    CHECK(full.allocateChunked(chunk,36,chunk,false)==kIOReturnSuccess &&
          native_adreno_chunk_live==NativeAdrenoChunkBudgetBytes);   /* the budget is exactly full */
    const unsigned created=fixture.created;   /* the chunk full took above is the only object so far */
    NativeAdrenoMemory noRoom;
    CHECK(noRoom.allocateChunked(chunk,36,chunk,false)==kIOReturnNoMemory && native_adreno_chunk_stats[4]==turned+2);
    CHECK(!noRoom.backed() && fixture.created==created && !std::strcmp(noRoom.lastFailure().stage,"chunks"));
    CHECK(full.release()==kIOReturnSuccess && native_adreno_chunk_live==NativeAdrenoChunkBudgetBytes-chunk);
    native_adreno_chunk_live=live;
    controls+=4;
    /* A chunked BO the connection advertises as purgeable: the two states that change nothing succeed and report NonVolatile, only
     * Volatile and Empty are unsupported, and the BO says it is not purgeable. */
    reset();
    NativeAdrenoMemory pinned;
    CHECK(pinned.allocateChunked(2*chunk,36,2*chunk,false)==kIOReturnSuccess);
    CHECK(!pinned.purgeable() && !pinned.parkable() && !pinned.volatileBacking());
    uint32_t reported=NativeAdrenoPurgeableVolatile;
    CHECK(pinned.setPurgeable(NativeAdrenoPurgeableKeepCurrent,&reported)==kIOReturnSuccess &&
          reported==NativeAdrenoPurgeableNonVolatile);
    reported=NativeAdrenoPurgeableVolatile;
    CHECK(pinned.setPurgeable(NativeAdrenoPurgeableNonVolatile,&reported)==kIOReturnSuccess &&
          reported==NativeAdrenoPurgeableNonVolatile && !pinned.quarantined() && pinned.chunked());
    CHECK(pinned.setPurgeable(NativeAdrenoPurgeableVolatile,&reported)==kIOReturnUnsupported);
    CHECK(pinned.setPurgeable(NativeAdrenoPurgeableEmpty,&reported)==kIOReturnUnsupported);
    CHECK(!pinned.volatileBacking() && !fixture.completed && native_adreno_chunk_live==live+2*chunk);
    CHECK(pinned.release()==kIOReturnSuccess && native_adreno_chunk_live==live);
    controls+=3;
    std::printf("PASS: chunked 64 KiB backing: %u controls (one span per chunk and the adjacent merge, the chunks' CPU view and "
        "zero fill, physical-span maintenance, no charge, no park or purge, the counts row, unaligned chunks counted, the silent "
        "fallback to the page list, argument refusals below 64 KiB, four failure stages, the quarantine, the live-byte bound and "
        "its fallback to the charged page list, the two no-op purgeable states on a chunked BO)\n",controls);
    return controls;
}

/* Abort after a successful prepare, fail the second prepare, fail the scattered
 * allocation with a hole between two successes, or lose the CPU view at publication. */
static void partialChunks()
{
    constexpr size_t block=NativeAdrenoBlockBytes,bytes=3*block;
    static uint32_t cancel;
    for(unsigned fault=0;fault<5;++fault) {
        reset();
        const auto live=native_adreno_chunk_live;
        NativeAdrenoMemory memory;
        cancel=0;
        if(fault==0)fixture.prepare_hook=[](size_t) {
            __atomic_store_n(&cancel,1u,__ATOMIC_RELEASE);
            return kIOReturnSuccess;
        };
        if(fault==1)fixture.prepare_fail_at=2;
        if(fault==2)fixture.allocation_hook=[](unsigned options,size_t) {
            if(!(options&kIOMemoryPhysicallyContiguous) || fixture.created==2)fixture.allocation_fail_count=1;
        };
        if(fault==3)fixture.null_mapping=true;
        if(fault==4)fixture.prepare_hook=[](size_t) {
            if(fixture.prepared==3)fixture.allocation_fail=true;
            return kIOReturnSuccess;
        };
        const IOReturn status=memory.allocateChunked(bytes,36,bytes,false,&cancel);
        CHECK(status==(fault==0?kIOReturnAborted:fault==1?kIOReturnIOError:fault==3?kIOReturnUnsupported:kIOReturnNoMemory));
        CHECK(fixture.created && fixture.completed==fixture.prepared-(fault==1) && fixture.released==fixture.created);
        CHECK(!memory.quarantined() && !memory.backed() && !memory.chunked() && !memory.release() &&
              native_adreno_chunk_live==live && !fixture.multi_live && fixture.live.empty() && fixture.metadata.empty());
    }
    reset();
    std::puts("PASS: five partial chunk failures balance prepares, views, descriptors and live bytes");
}

/* Review P1 (smmu-64k, NativeAdrenoMemory.cpp allocateChunks): the shared chunk budget is RESERVED with a
 * compare/exchange before the first chunk is taken, instead of read and added after every chunk is wired and
 * published. These four cover the reservation: interleaved admission under threads (the total never passes the
 * budget and the rest falls to the charged page list), every failure that returns the backing unwinding it
 * exactly once (the chunk-pointer array included), a quarantined BO keeping it while its chunks stay wired, and
 * release subtracting it once. */
static unsigned chunkedBudgetReservation()
{
    unsigned controls=0;
    constexpr size_t chunk=size_t(64)<<10;
    const uint64_t base=native_adreno_chunk_live;
    /* (a) interleaved admission: T threads race for a budget with room for exactly K chunks. Every reservation goes
     * through the compare/exchange, so exactly K get in and the total never passes the budget; the turned-away
     * requests fall to the charged page list. wc=true keeps the two unlocked fixture counters (cache/physical
     * maintenance) out of the race. */
    reset();
    {
        const unsigned K=4,T=16;
        const uint64_t room=NativeAdrenoChunkBudgetBytes-uint64_t(K)*chunk;
        native_adreno_chunk_live=room;
        const uint64_t turned=native_adreno_chunk_stats[4];
        std::vector<NativeAdrenoMemory *> held;
        std::mutex heldMutex;
        std::vector<std::thread> threads;
        threads.reserve(T);
        for(unsigned t=0;t<T;++t)threads.emplace_back([&]{
            NativeAdrenoMemory *m=new NativeAdrenoMemory;
            if(m->allocateChunked(chunk,36,chunk,true)==kIOReturnSuccess) {
                std::lock_guard<std::mutex> g(heldMutex);held.push_back(m);
            } else delete m;
        });
        for(auto &th:threads)th.join();
        CHECK(held.size()==K);
        CHECK(native_adreno_chunk_live==NativeAdrenoChunkBudgetBytes);   /* exactly K reserved; never over */
        CHECK(native_adreno_chunk_stats[4]==turned+uint64_t(T-K));
        /* while the budget is full the refused request falls back to the charged page list */
        NativeAdrenoMemory fallback;
        CHECK(fallback.allocateChunked(chunk,36,chunk,false)==kIOReturnNoMemory);
        CHECK(fallback.allocateUser(chunk,36,chunk,false)==kIOReturnSuccess && !fallback.chunked());
        CHECK(native_adreno_chunk_live==NativeAdrenoChunkBudgetBytes);   /* the page list touches neither total */
        CHECK(fallback.release()==kIOReturnSuccess);
        for(auto *m:held) {CHECK(m->release()==kIOReturnSuccess);delete m;}
        CHECK(native_adreno_chunk_live==room);   /* each held BO left its reservation exactly once */
        native_adreno_chunk_live=base;
        controls+=8;
    }
    /* (b) every failure that returns the backing unwinds the reservation exactly once: the live total is back where
     * it was and the BO releases clean. The chunk-pointer array (no chunk taken) is included. */
    for(unsigned mode=0;mode<5;++mode) {
        reset();
        const uint64_t L=native_adreno_chunk_live;
        uint32_t cancel=1;
        NativeAdrenoMemory memory;
        IOReturn status;
        switch(mode) {
        case 0: fixture.metadata_fail=true;   /* the chunk-pointer array could not be had */
            status=memory.allocateChunked(2*chunk,36,2*chunk,false);
            CHECK(status==kIOReturnNoMemory);break;
        case 1: status=memory.allocateChunked(2*chunk,36,2*chunk,false,&cancel);   /* cancelled before the first chunk */
            CHECK(status==kIOReturnAborted);break;
        case 2: fixture.allocation_fail=true;   /* the first chunk could not be had */
            status=memory.allocateChunked(2*chunk,36,2*chunk,false);
            CHECK(status==kIOReturnNoMemory);break;
        case 3: fixture.prepare_fail=true;   /* failed prepare takes no complete */
            status=memory.allocateChunked(2*chunk,36,2*chunk,false);
            CHECK(status==kIOReturnIOError);break;
        default: fixture.allocation_hook=seeChunkMetadata;   /* the chunks are wired, the span array is what cannot be had */
            status=memory.allocateChunked(2*chunk,36,2*chunk,false);
            CHECK(status==kIOReturnNoMemory);break;
        }
        CHECK(!memory.backed() && !memory.chunked() && !memory.quarantined());
        CHECK(native_adreno_chunk_live==L);   /* the reservation left exactly once */
        CHECK(memory.release()==kIOReturnSuccess && native_adreno_chunk_live==L);   /* and never a second time */
        controls++;
    }
    /* (c) a quarantined BO keeps its reservation: its chunks stay wired and counted, release() refuses, and the
     * reservation leaves only when the chunks actually go. */
    reset();
    const uint64_t L=native_adreno_chunk_live;
    NativeAdrenoMemory stuck;
    CHECK(stuck.allocateChunked(2*chunk,36,2*chunk,false)==kIOReturnSuccess &&
          native_adreno_chunk_live==L+2*chunk);
    fixture.complete_fail=true;
    CHECK(stuck.release()==kIOReturnIOError && stuck.quarantined() && native_adreno_chunk_live==L+2*chunk);
    CHECK(stuck.release()==kIOReturnBusy && native_adreno_chunk_live==L+2*chunk);
    fixture.complete_fail=false;
    discardChunksAfterQuarantine(stuck);   /* the wired chunks go behind the BO's back; the reservation left with them */
    native_adreno_chunk_live=L;
    controls+=3;
    /* (d) release subtracts the reservation exactly once. */
    reset();
    NativeAdrenoMemory released;
    CHECK(released.allocateChunked(2*chunk,36,2*chunk,false)==kIOReturnSuccess &&
          native_adreno_chunk_live==L+2*chunk);
    CHECK(released.release()==kIOReturnSuccess && native_adreno_chunk_live==L);
    CHECK(released.release()==kIOReturnSuccess && native_adreno_chunk_live==L);   /* never twice */
    controls+=2;
    native_adreno_chunk_live=base;
    std::printf("PASS: chunk-budget reservation: %u controls (interleaved admission under threads reserves exactly the "
        "room and turns the rest to the charged page list, five failure paths each unwind the reservation exactly once "
        "with the chunk-pointer array included, a quarantined BO keeps it while its chunks stay wired, release "
        "subtracts it once)\n",controls);
    return controls;
}

/* Hold one BoAlloc inside its first prepare. A shortage must stop it even
 * when another connection frees enough chunks and a parked BO resumes. */
static void pressureDuringPrepare()
{
    reset();
    static constexpr size_t group=NativeAdrenoChunkBytes,block=NativeAdrenoBlockBytes;
    const uint64_t live=native_adreno_chunk_live;
    NativeAdrenoMemory held,parked,pending;
    CHECK(!held.allocateChunked(group,36,group,true));
    CHECK(!parked.allocateUser(group,36,group,true) && !parked.park());
    static std::atomic<bool> entered,proceed;
    entered=false;proceed=false;
    fixture.prepare_hook=[](size_t bytes) {
        CHECK(bytes==group);
        if(!entered.exchange(true))while(!proceed.load())std::this_thread::yield();   /* the pending BO's first run */
        return kIOReturnSuccess;
    };
    std::thread alloc([&] {
        CHECK(pending.allocateChunked(2*block,36,2*block,true)==kIOReturnNoResources);
    });
    while(!entered.load())std::this_thread::yield();
    native_adreno_pressure.note(NativeAdrenoPressureNormal,true);
    std::thread resume([&] {CHECK(!parked.resume(36));});
    CHECK(!held.release());
    proceed=true;
    alloc.join();resume.join();
    fixture.prepare_hook=nullptr;
    CHECK(!pending.backed() && !pending.quarantined() && native_adreno_chunk_live==live);
    CHECK(parked.parkable() && !parked.release());
    native_adreno_pressure.tick([](uint32_t,bool shortage) {CHECK(shortage);return kIOReturnSuccess;});
    CHECK(fixture.prepared==fixture.completed && fixture.created==fixture.released &&
          fixture.live.empty() && fixture.metadata.empty() && !fixture.multi_live);
    std::puts("PASS: pressure during prepare with concurrent resume and release");
}

static void busyReclaimTick()
{
    reset();
    auto &pressure=native_adreno_pressure;
    constexpr size_t block=NativeAdrenoBlockBytes;
    const uint64_t live=native_adreno_chunk_live;
    NativeAdrenoMemory memory;
    pressure.note(NativeAdrenoPressureNormal,true);
    unsigned passes=0;
    const auto pass=[&](uint32_t level,bool shortage) {
        CHECK(level==NativeAdrenoPressureNormal && shortage && !pressure.allowChunks());
        if(++passes==1)return kIOReturnBusy;
        if(passes==2)pressure.note(level,true);   /* a new shortage during a successful pass */
        return kIOReturnSuccess;
    };
    for(unsigned i=1;i<=2;++i) {
        pressure.tick(pass);
        pressure.note(NativeAdrenoPressureNormal,false);
        CHECK(passes==i && !pressure.allowChunks());
        CHECK(memory.allocateChunked(block,36,block,true)==kIOReturnNoResources);
        CHECK(!fixture.created && !memory.backed() && native_adreno_chunk_live==live);
    }
    pressure.tick(pass);
    CHECK(passes==3 && pressure.allowChunks());
    CHECK(!memory.allocateChunked(block,36,block,true) && memory.chunked());
    CHECK(!memory.release() && native_adreno_chunk_live==live);
    std::puts("PASS: busy reclaim and renewed shortage block wired chunks until a clean tick");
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

/* Task-import park/resume, written from the fix spec (REA-ws-import-residency.md section 6 item 2): an idle task import parks and
 * its wired pages go back with one complete(); a device reference (a job's hold) keeps it unparked; a scanout import never parks;
 * a resume re-wires the same physical pages (the span layout is identical to the one the import laid out); repeated park/resume
 * cycles leave no accounting drift (import bytes and the parked/volatile totals move exactly as before the first park); releasing
 * a parked import returns every live-import count. The fixture scatters the user range one page per span. */
static void importParkCycle()
{
    reset();
    const auto before=NativeAdrenoMemory::backingTotals();
    const unsigned liveBefore=fixture.imports_live;
    constexpr size_t page=4096,bytes=4*page;
    NativeAdrenoMemory memory;
    CHECK(memory.importTask(reinterpret_cast<void *>(2),0x20000000,bytes,36,bytes)==kIOReturnSuccess);
    CHECK(memory.imported() && !memory.scanout() && memory.spanCount()==4 && memory.bytes()==bytes);
    uint32_t imports=0;NativeAdrenoMemory::usage(nullptr,nullptr,&imports);CHECK(imports==1);
    CHECK(fixture.imports_live==liveBefore+1 && fixture.prepared==1 && !fixture.completed);
    CHECK(memory.parkable() && !memory.parked());
    /* Capture the wired layout: a resume must map these same pages again. */
    NativeAdrenoPhysicalSpan layout[4];
    for(size_t i=0;i<4;++i)layout[i]=memory.spans()[i];

    /* In flight: a device reference keeps the pages wired, the park is refused, nothing is unwired. */
    CHECK(memory.holdForDevice()==kIOReturnSuccess && memory.deviceReferences()==1);
    CHECK(memory.park()==kIOReturnBusy && !fixture.completed && !memory.parked() && memory.spanCount()==4);
    CHECK(memory.retireAfterQuiescence()==kIOReturnSuccess && !memory.deviceReferences());

    /* Idle: the park unwires with exactly one complete(), drops the spans, keeps the import bytes accounted. */
    CHECK(memory.park()==kIOReturnSuccess && memory.parked() && !memory.spanCount());
    CHECK(fixture.completed==1 && fixture.released==0 && fixture.imports_live==liveBefore+1);
    CHECK(memory.bytes()==bytes && memory.imported());
    CHECK(NativeAdrenoMemory::backingTotals().imports==before.imports+bytes);   /* import bytes stay: the accounting follows the import's life */
    CHECK(NativeAdrenoMemory::backingTotals().parked==before.parked && NativeAdrenoMemory::backingTotals().volatile_bytes==before.volatile_bytes);
    CHECK(memory.holdForDevice()==kIOReturnNotReady);   /* parked: no spans to hold a device against */
    CHECK(memory.park()==kIOReturnBusy);               /* a parked import parks again only after a job resumes it */
    NativeAdrenoMemory::usage(nullptr,nullptr,&imports);CHECK(imports==1);

    /* The display lease holds the mapping too: never parkable while the presenter keeps it. */
    CHECK(memory.displayLease().begin());
    CHECK(!memory.parkable() && memory.park()==kIOReturnBusy);
    memory.displayLease().end();

    /* The resume re-wires and maps the same pages: identical span layout, accounting restored exactly. */
    const unsigned preparedBefore=fixture.prepared,completedBefore=fixture.completed;
    CHECK(memory.resume(36)==kIOReturnSuccess && !memory.parked() && memory.spanCount()==4);
    for(size_t i=0;i<4;++i) {const auto &s=memory.spans()[i];CHECK(s.offset==layout[i].offset && s.physical==layout[i].physical && s.bytes==layout[i].bytes);}
    CHECK(fixture.prepared==preparedBefore+1 && fixture.completed==completedBefore);
    CHECK(NativeAdrenoMemory::backingTotals().imports==before.imports+bytes);

    /* A resume whose re-wire fails leaves the import parked: the same pages stay unwired, no partial span list. */
    CHECK(memory.park()==kIOReturnSuccess);
    fixture.prepare_fail=true;
    CHECK(memory.resume(36)==kIOReturnIOError && memory.parked() && !memory.spanCount());
    CHECK(fixture.prepared==preparedBefore+2);
    fixture.prepare_fail=false;
    CHECK(memory.resume(36)==kIOReturnSuccess && !memory.parked() && memory.spanCount()==4);
    for(size_t i=0;i<4;++i) {const auto &s=memory.spans()[i];CHECK(s.offset==layout[i].offset && s.physical==layout[i].physical && s.bytes==layout[i].bytes);}

    /* Repeated cycles: three more park/resume pairs, each unwiring with one complete() and rewiring with one prepare(),
     * the same pages every time, no import-byte or parked-total drift anywhere. */
    const unsigned cycleCompleted=fixture.completed,cyclePrepared=fixture.prepared;
    for(unsigned cycle=0;cycle<3;++cycle) {
        CHECK(memory.park()==kIOReturnSuccess && fixture.completed==cycleCompleted+1+cycle);
        CHECK(memory.parked() && !memory.spanCount());
        CHECK(memory.resume(36)==kIOReturnSuccess && fixture.prepared==cyclePrepared+1+cycle);
        CHECK(!memory.parked() && memory.spanCount()==4);
        for(size_t i=0;i<4;++i) {const auto &s=memory.spans()[i];CHECK(s.offset==layout[i].offset && s.physical==layout[i].physical && s.bytes==layout[i].bytes);}
        CHECK(NativeAdrenoMemory::backingTotals().imports==before.imports+bytes);
        CHECK(NativeAdrenoMemory::backingTotals().parked==before.parked);
        NativeAdrenoMemory::usage(nullptr,nullptr,&imports);CHECK(imports==1);
    }

    /* A scanout import never parks, however idle: the GPU writes it and the presenter's device reference holds it. */
    IOMemoryDescriptor *scanout=IOMemoryDescriptor::withAddressRange(0x7f000000,0x10000,kIOMemoryMapperNone,reinterpret_cast<void *>(2));
    CHECK(scanout && fixture.imports_live==liveBefore+2);
    NativeAdrenoMemory scan;
    CHECK(scan.importDevice(scanout,0,2*page)==kIOReturnSuccess && scan.scanout() && !scan.imported());
    CHECK(scan.spanCount()==2 && scan.deviceReferences()==0);
    CHECK(!scan.parkable() && !scan.parked() && scan.park()==kIOReturnBusy);
    CHECK(scan.holdForDevice()==kIOReturnSuccess && scan.park()==kIOReturnBusy && !scan.parked());
    CHECK(scan.retireAfterQuiescence()==kIOReturnSuccess);
    CHECK(!scan.parkable() && scan.park()==kIOReturnBusy && scan.spanCount()==2);   /* still no park, spans intact */

    /* Release after park: every live-import count goes back, the descriptor is given up without a second complete(). */
    CHECK(memory.park()==kIOReturnSuccess);
    const unsigned releasedBefore=fixture.released,completedNow=fixture.completed;
    CHECK(memory.release()==kIOReturnSuccess && fixture.imports_live==liveBefore+1);   /* the scanout descriptor still lives */
    CHECK(fixture.completed==completedNow && fixture.released==releasedBefore);         /* already unwired: release does not complete again */
    NativeAdrenoMemory::usage(nullptr,nullptr,&imports);CHECK(imports==1);             /* only the scanout import counts now */
    CHECK(NativeAdrenoMemory::backingTotals().imports==before.imports+2*page);
    CHECK(scan.release()==kIOReturnSuccess);
    scanout->release();
    CHECK(fixture.imports_live==liveBefore);
    NativeAdrenoMemory::usage(nullptr,nullptr,&imports);CHECK(!imports);
    CHECK(NativeAdrenoMemory::backingTotals().imports==before.imports);
    CHECK(!fixture.metadata.size());
    std::puts("PASS: task-import park/resume: idle parks and unwires, job and scanout and lease keep it, resume maps the same pages, "
        "cycles leave no drift, release after park zeroes the live imports");
}

static void importResumeWalkFailure()
{
    constexpr size_t bytes=2*4096;
    for(bool failComplete:{false,true}) {
        reset();
        const auto before=NativeAdrenoMemory::backingTotals();
        // The first page fits in 32 bits, the second does not. A 32-bit resume leaves a partial walk to roll back.
        fixture.next_physical=UINT64_C(0xfffff000);
        NativeAdrenoMemory memory;
        CHECK(memory.importTask(reinterpret_cast<void *>(2),0x20000000,bytes,36,bytes)==kIOReturnSuccess);
        CHECK(memory.park()==kIOReturnSuccess && memory.parked());
        fixture.complete_fail=failComplete;
        const auto segments=fixture.segment_calls;
        CHECK(memory.resume(32)==kIOReturnUnsupported && !memory.spanCount());
        CHECK(fixture.prepared==2 && fixture.completed==2 && fixture.segment_calls==segments+2);
        CHECK(fixture.imports_live==1 && NativeAdrenoMemory::backingTotals().imports==before.imports+bytes);
        if(failComplete) {
            CHECK(memory.quarantined() && !memory.parked());
            CHECK(memory.resume(36)==kIOReturnNotReady && memory.holdForDevice()==kIOReturnNotReady);
            CHECK(memory.release()==kIOReturnBusy && memory.backed());
            CHECK(fixture.prepared==2 && fixture.completed==2 && fixture.imports_live==1);
            discardFixtureAfterQuarantine();
        } else {
            CHECK(!memory.quarantined() && memory.parked());
            CHECK(memory.resume(36)==kIOReturnSuccess && memory.spanCount()==2);
            CHECK(memory.release()==kIOReturnSuccess && !fixture.imports_live);
            CHECK(fixture.prepared==3 && fixture.completed==3 && NativeAdrenoMemory::backingTotals().imports==before.imports);
        }
    }
    std::puts("PASS: import resume walk failure rolls back or quarantines the descriptor when complete fails");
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
    pageableLifecycle();importParkCycle();unmappedBacking();importFailureStages();physicalBatchDispatch();
    auto profiles=successes(),failure_controls=failures(),argument_controls=arguments();reset();
    chunkedBacking();partialChunks();chunkedBudgetReservation();pressureDuringPrepare();busyReclaimTick();
    const unsigned scanout=scanoutImports(),runs=maintenanceRuns();
    importResumeWalkFailure();  // Run last because quarantine intentionally retains the driver's import accounting.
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
