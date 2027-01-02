/* SPDX-License-Identifier: MIT */
/* UniXNU-piano (2026-11-23, GPU-PAGED P1, private host-checks/20261122-gpu-paged/P1-GATE.md): the GPU VM's paged mode
 * (piano-gpu-mem=paged) over the IOKit doubles and the A830 SMMU model (its TLB I/O: single 64-bit TLBIVAL, 32-bit TLBIASID and
 * TLBSYNC). What it shows: the paged root encodes the same context image as the live table pool but for TTBR0; maps write exactly the
 * kit's leaves from each BO's spans, read no SMMU register and keep one record per mapping; reserve-then-commit refusals (table
 * pages) write nothing and never poison; unmaps never unlink a table and invalidate
 * by page up to 512 pages, else by ASID; the tick's trim unlinks emptied tables, issues one TLBIASID + TLBSYNC and frees the pages only
 * after a successful sync; findAddress, largestClientHole, handleAt and locate over the records; the table audit; poisoning keeps every
 * page. Then the replay of the gpu-paged0c H-on peak (console.out:48282: 54 clients, 7625 objects, 4003 MiB by client, all scattered
 * one page per span, as paged mode backs them) plus the Metal image check's 96 + 187 MiB: refusals, table pages, chunks, records, the
 * TLB plans of unmapping it all, the trim. `test_p1vm --replay` runs the peak at full size (about 4.3 GiB of host memory); the suite
 * runs it at 1/16 of the bytes with every object kept. No hardware is touched. */
// The IOKit doubles use task_t for their opaque fixture objects. Here the Mach
// SDK is also needed to read a real host userspace range, including an unmapped tail.
#define task_t host_mach_task_t
#include <mach/mach.h>
#include <mach/mach_vm.h>
#undef task_t
#undef VM_LEDGER_FLAG_FROM_KERNEL
#include "XnuMemoryFixture.h"
#include "JobsDone.h"
#include "A830SmmuModel.h"
#include "NativeAdrenoVm.h"
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoKopt.h"
#include "NativeAdrenoPoolBypass.h"
#include "NativeAdrenoSmmuContext.h"
#include "NativeAdrenoPagedLine.h"
#ifdef ADRENO830_MACOS
#include "NativeAdrenoPublish.h"
#endif
#include <algorithm>
#include <functional>
#include <chrono>
#include <sys/mman.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
extern "C" {extern uint64_t (*native_adreno_vm_now_us)(void);}
#include <vector>
#undef CHECK
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{CHECK(out);*out={};return kIOReturnSuccess;}
static unsigned tableCleans;
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    CHECK(mapping && bytes && !(((uintptr_t)mapping|bytes)&4095));
    ++fixture.cache_calls;if(bytes==4096 && op==NativeAdrenoClean)++tableCleans;
    return fixture.cache_calls==fixture.cache_fail_call?kIOReturnIOError:kIOReturnSuccess;
}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool){return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || op>NativeAdrenoInvalidate)std::abort();
    ++fixture.physical_calls;fixture.physical_bytes+=bytes;return kIOReturnSuccess;
}
static uint64_t nowUs() {return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}

static A830SmmuModel model;
struct Programmer {IOReturn verify=kIOReturnSuccess;unsigned verifies=0,faults=0,tlb_reads=0,tlb_limit=0;};
static Programmer prog;
static int tableRead32(void *cookie,size_t at,uint32_t *v)
{
    if((at&0xFFF)==0x7F4 && prog.tlb_limit && ++prog.tlb_reads>prog.tlb_limit)return 1;   /* the sync's budget ran out */
    return A830SmmuModel::read32(cookie,at,v);
}
static ArmSmmu4KIo tableIo;
static IOReturn verify(void *,unsigned bank,const ArmSmmu4KStream *s,size_t n)
{CHECK(bank==0 && s && n==2 && s[0].sid==0 && s[1].sid==1);++prog.verifies;return prog.verify;}
static IOReturn faultStreams(void *,unsigned bank,const ArmSmmu4KStream *,size_t n)
{CHECK(bank==0 && n==2);++prog.faults;return kIOReturnSuccess;}
static IOReturn unused(void *,unsigned,const ArmSmmu4KStream *) {CHECK(0);return kIOReturnUnsupported;}
static IOReturn unusedProgram(void *,unsigned,const ArmSmmu4KContextImage *,uint64_t,NativeAdrenoSmmuProgramReport *) {CHECK(0);return 1;}
static IOReturn unusedDisable(void *,unsigned) {CHECK(0);return kIOReturnUnsupported;}
static NativeAdrenoSmmuProgrammer programmer;
static const ArmSmmu4KStream routes[2]={{0,0},{3,1}};
static unsigned checks;
#define OK(x) do {CHECK(x);++checks;} while(0)
/* The refusal reason is recorded in macOS builds only (NativeAdrenoVmRefusal). */
#ifdef ADRENO830_MACOS
#define WHY(got,want) ((got)==NativeAdrenoVmWhy##want)
#else
#define WHY(got,want) ((void)(got),true)
#endif

static void smmuReset()
{
    model.boot(91);prog=Programmer{};
    tableIo=model.io;tableIo.read32=tableRead32;
    programmer={&prog,&tableIo,0x4C017E18,0x40000015,0x5511,unused,unusedProgram,unused,verify,faultStreams,unusedDisable};
}
/* The board's bring-up order for paged mode: preparePaged (root), the context's image on it, then attachPaged. */
struct Paged {
    NativeAdrenoVm vm;
    NativeAdrenoSmmuContext smmu;
    uint64_t root=0;
};
#ifdef ADRENO830_MACOS
static constexpr unsigned InputBits=48;   /* the SMMU's whole input, as the kext opens it */
#else
static constexpr unsigned InputBits=39;
#endif
static NativeAdrenoVmPagedConfig config(uint64_t aperture=UINT64_C(64)<<30,size_t table_cap=0)
{
    NativeAdrenoVmPagedConfig c;
    c.input_bits=36;c.output_bits=36;   /* SM8750: IDR2 0x5511, OAS 36 */c.aperture=aperture;
    if(table_cap)c.table_cap_pages=table_cap;
    return c;
}
static IOReturn up(Paged &p,const NativeAdrenoVmPagedConfig &c)
{
    smmuReset();
    IOReturn status=p.vm.preparePaged(c,&p.root);
    if(status)return status;
    const size_t leaves=std::min(size_t(c.aperture/4096),size_t(NativeAdrenoSmmuContext::MaxLeaves));
    status=p.smmu.preparePaged(p.root,c.aperture,leaves,0,1,4000,c.output_bits,c.input_bits);
    if(status)return status;
    const NativeAdrenoSmmuBinding binding{&programmer,p.smmu.configHandle(),0,A830SmmuModel::cb(0),routes,2};
    status=p.vm.attachPaged(binding,1000);
    if(!status)status=p.vm.reserveWindow(0,0x100000);
    if(!status)status=p.vm.reserveWindow(0x4000000,0xC00000);
    return status;
}
static void down(Paged &p)
{
    CHECK(p.vm.objectCount()==0 && !p.vm.detach() && !p.vm.releasePaged());
    CHECK(fixture.live.empty() && fixture.metadata.empty());
}
static IOReturn clientMap(NativeAdrenoVm &vm,NativeAdrenoMemory *m,uint64_t iova,unsigned perms,uint64_t *handle,bool,
    uint8_t *why=nullptr)
{
#ifdef ADRENO830_MACOS
    NativeAdrenoVmRefusal r{};
    const IOReturn status=vm.mapClient(m,iova,perms,0,2,handle,&r);
    if(why)*why=r.why;
    return status;
#else
    if(why)*why=0;
    return vm.mapClient(m,iova,perms,0,2,handle);
#endif
}
static NativeAdrenoVmPagedStats stats(const NativeAdrenoVm &vm) {NativeAdrenoVmPagedStats s;vm.pagedStats(&s);return s;}

static void multiAliasBucket()
{
    const auto saved=NativeAdrenoVm::coherence();
    NativeAdrenoVm::setCoherence(NativeAdrenoCoherenceReadImports);
    NativeAdrenoMemory::setKopt(NativeAdrenoKoptSupported);
    Paged p;
    CHECK(!up(p,config()));
    constexpr uint64_t base=0x30000000, bytes=8192;
    NativeAdrenoMemory alias,other;
    fixture.next_physical=0x17ffff000ULL; // two adjacent buckets
    CHECK(!alias.importTask(reinterpret_cast<void *>(2),0x40000000,bytes,36,bytes));
    CHECK((alias.spans()[0].physical&0x1fffff)==0x1ff000);
    CHECK(!other.importTask(reinterpret_cast<void *>(2),0x41000000,4096,36,4096));
    NativeAdrenoPagedAliases index;
    const uint64_t pfn=alias.spans()[0].physical>>12;
    uint32_t owner=0;
    CHECK(index.prepare(alias) && !index.findPage(pfn,owner));
    index.change(alias,0,4,true);
    index.change(alias,NativeAdrenoVmMaxObjects-1,4,true);
    CHECK(index.findPage(pfn,owner) && owner==UINT32_MAX);
    index.change(alias,0,0,false);
    CHECK(index.findPage(pfn,owner) && owner==NativeAdrenoVmMaxObjects-1);
    CHECK(!index.compatible(alias,7) && index.compatible(alias,4));
    index.change(alias,NativeAdrenoVmMaxObjects-1,0,false);
    CHECK(!index.findPage(pfn,owner) && index.compatible(alias,7));
    index.release();
    CHECK(!index.findPage(pfn,owner));
    uint64_t handles[300]{},marker=0;
    CHECK(!p.vm.mapClient(&other,base-bytes,1,1,3,&marker));
    const auto before=native_adreno_import_preflight;
    for(unsigned i=0;i<300;++i)
        CHECK(!p.vm.mapClient(&alias,base+i*bytes,3,0,2,&handles[i]));
    CHECK(native_adreno_import_preflight.fallback==before.fallback);
    CHECK(native_adreno_import_preflight.degraded==before.degraded);
    for(unsigned i=0;i<299;++i)CHECK(!p.vm.unmap(handles[(i*7)%300]));
    uint64_t retry=0;
    CHECK(p.vm.mapClient(&alias,base,1,1,3,&retry)==kIOReturnBadArgument && !retry);
    CHECK(!p.vm.unmap(handles[(299*7)%300]));
    CHECK(!p.vm.mapClient(&alias,base,1,1,3,&retry));
    CHECK(!p.vm.unmap(retry) && !p.vm.unmap(marker));
    CHECK(!alias.release() && !other.release());
    down(p);
    NativeAdrenoMemory::setKopt(NativeAdrenoKoptAll);
    NativeAdrenoVm::setCoherence(saved);
    std::puts("PASS: 300 aliases across two buckets, arbitrary eviction, last removal and class reuse");
}

static void importPreflight()
{
    constexpr uint64_t base=0x20000000;
    void *const task=reinterpret_cast<void *>(2);
    const unsigned coherence=NativeAdrenoVm::coherence();
    NativeAdrenoVm::setCoherence(NativeAdrenoCoherenceReadImports);
    for(unsigned mode=0;mode<3;++mode) {
        const bool enabled=mode!=0, oom=mode==2;
        NativeAdrenoMemory::setKopt(NativeAdrenoKoptAll|(enabled?uint32_t(NativeAdrenoKoptImportPreflight):0));
        const auto before=native_adreno_import_preflight;
        Paged p;
        CHECK(!up(p,config()));
        NativeAdrenoMemory first,alias,other;
        CHECK(!first.importTask(task,0x40000000,4096,36,4096));
        fixture.next_physical=first.spans()[0].physical;
        CHECK(!alias.importTask(task,0x40010000,4096,36,4096) && alias.spans()[0].physical==first.spans()[0].physical);
        CHECK(!other.importTask(task,0x40020000,4096,36,4096) && other.spans()[0].physical!=first.spans()[0].physical);
        uint64_t a=0,b=0,c=0;
        if(oom) {
            /* No index node, no mapping: refused with nothing committed, and the next attempt succeeds. */
            fixture.metadata_fail=true;
            CHECK(p.vm.mapClient(&first,base,3,0,2,&a)==kIOReturnNoMemory && !a && !p.vm.objectCount() && !p.vm.poisoned());
            fixture.metadata_fail=false;
        }
        CHECK(!p.vm.mapClient(&first,base,3,0,2,&a));
        CHECK(!p.vm.mapClient(&alias,base+4096,3,0,2,&b));
        CHECK(!p.vm.mapClient(&other,base+8192,1,1,3,&c));
        CHECK(native_adreno_import_preflight.indexed==before.indexed+enabled);
        CHECK(native_adreno_import_preflight.degraded==before.degraded);
        uint64_t rejected=0;
        CHECK(p.vm.mapClient(&alias,base+12288,1,1,3,&rejected)==kIOReturnBadArgument && !rejected);
        /* Unmap the slot the PFN named, then reuse it for a different PFN. The alias still exists. */
        CHECK(!p.vm.unmap(a) && !p.vm.mapClient(&other,base,1,1,3,&a));
        CHECK(p.vm.mapClient(&alias,base+12288,1,1,3,&rejected)==kIOReturnBadArgument && !rejected);
        CHECK(!p.vm.unmap(b) && !p.vm.mapClient(&alias,base+12288,1,1,3,&b));
        CHECK(native_adreno_import_preflight.fallback==before.fallback+(enabled?2:0));
        char line[NativeAdrenoP0bLineBytes];
        constexpr unsigned preflightRow=NativeAdrenoPaths+5+NativeAdrenoP0bMapKinds;
        CHECK((NativeAdrenoBackingLine(preflightRow,line,sizeof line)>0)==enabled);
        if(enabled)CHECK(strstr(line,"import preflight indexed=")==line && strstr(line," degraded="));
        ArmSmmu4KPagedAuditResult audit{};
        CHECK(!p.vm.poisoned() && !p.vm.auditTables(&audit) && audit.leaves==3);
        CHECK(!p.vm.unmap(a) && !p.vm.unmap(b) && !p.vm.unmap(c));
        /* At level 2 both RO and RW aliases of these same pages are WB+IS. */
        NativeAdrenoVm::setCoherence(NativeAdrenoCoherenceCached);
        CHECK(!p.vm.mapClient(&first,base,3,1,3,&a));
        CHECK(!p.vm.mapClient(&alias,base+4096,1,0,2,&b));
        CHECK(!p.vm.auditTables(&audit) && audit.leaves==2 && !p.vm.maintainedCount());
        CHECK(!p.vm.unmap(b) && !p.vm.unmap(a));
        NativeAdrenoVm::setCoherence(NativeAdrenoCoherenceReadImports);
        CHECK(!first.release() && !alias.release() && !other.release());
        down(p);
    }
    NativeAdrenoMemory::setKopt(NativeAdrenoKoptAll);
    NativeAdrenoVm::setCoherence(coherence);
    std::puts("PASS: paged import preflight: default buckets, indexed accept, duplicate and removed owner, slot reuse, index OOM refusal");
}
/* A poisoned VM keeps every page and reference by design; the host frees the doubles' storage by hand. */
static void scrap()
{
    for(auto *d:fixture.live) {std::free(d->raw);delete d;}
    fixture.live.clear();
    for(void *m:fixture.metadata)std::free(m);
    fixture.metadata.clear();
}

#ifdef ADRENO830_MACOS
/* The windows' edges through the VM: WindowServer's, the first one above 2^39 (the input size before 2026-12-23) and the last one below
 * 2^48, with the level-0 root and the whole address in every TLB invalidation. */
static void windowEdges()
{
    constexpr uint64_t gib=UINT64_C(1)<<30, page=4096;
    const NativeAdrenoPlaceMap places(UINT64_C(1)<<48);
    Paged p;
    auto cfg=config(UINT64_C(1)<<48);
    cfg.input_bits=48;
    OK(!up(p,cfg));
    ArmSmmu4KContextConfig context=*p.smmu.configuration();
    context.id0=programmer.id0;context.id2=programmer.id2;
    ArmSmmu4KContextImage image{};
    OK(!ArmSmmu4KEncodeContext(&context,&image) && (image.tcr&63)==16 && context.lower_tables->start_level==0);
    NativeAdrenoMemory bo;
    OK(!bo.allocateUser(2*page,36,2*page,true) && bo.spanCount()==1);
    const ArmSmmu4KPagedAttrs attrs{ArmSmmu4KRead|ArmSmmu4KWrite,0,2};
    const uint64_t physical=bo.spans()[0].physical;
    const NativeAdrenoClientWindow server=places.window(0),wide=places.window(12),last=places.window(places.count()-1);
    OK(wide.start==UINT64_C(1)<<39 && last.start+last.bytes==places.windowsEnd() && places.windowsEnd()>(UINT64_C(1)<<48)-40*gib);
    const uint64_t addresses[]={server.start,504*gib-page,server.start+server.bytes-2*page,wide.start,wide.start+wide.bytes-2*page,
        last.start,last.start+last.bytes-2*page};
    for(uint64_t address:addresses) {
        uint64_t handle=0;
        OK(!clientMap(p.vm,&bo,address,3,&handle,true) && handle);
        OK(p.vm.handleAt(address)==handle && p.vm.handleAt(address+page)==handle &&
           !p.vm.handleAt(uint32_t(address)) && !p.vm.pagedLeaf(uint32_t(address)));
        OK(p.vm.pagedLeaf(address)==ArmSmmu4KPagedLeaf(&attrs,physical) &&
           p.vm.pagedLeaf(address+page)==ArmSmmu4KPagedLeaf(&attrs,physical+page));
        model.tlbival.clear();
        OK(!p.vm.unmap(handle) && !p.vm.pagedLeaf(address) && !p.vm.pagedLeaf(address+page));
        OK(model.tlbival.size()==2 && model.tlbival[0]==((UINT64_C(1)<<48)|(address>>12)) &&
           model.tlbival[1]==((UINT64_C(1)<<48)|((address+page)>>12)));
    }
    OK(!bo.release());
    down(p);
    std::puts("PASS: the windows' edges (WindowServer's, the first above 2^39, the last below 2^48), the level-0 root and full-width TLB invalidation");
}
#endif

/* The paged root's image: the live pool's TCR/MAIR/CBAR at the same input size, TTBR0 = the root and the ASID. */
static void image()
{
    Paged p;
    OK(up(p,config())==kIOReturnSuccess && p.root && !(p.root&4095) && prog.verifies==1 && p.vm.attached() && p.vm.paged());
    ArmSmmu4KContextConfig paged=*p.smmu.configuration();paged.id0=0x4C017E18;paged.id2=0x5511;
    ArmSmmu4KContextImage a{},b{};
    OK(ArmSmmu4KEncodeContext(&paged,&a)==ArmSmmu4KSuccess && (a.ttbr0&UINT64_C(0x0000fffffffff000))==p.root && a.ttbr0>>48==1);
    NativeAdrenoMemory tables;
    NativeAdrenoSmmuContext live;
    CHECK(!tables.allocate(64*4096,36,true,64*4096));
    OK(!live.prepare(&tables,0,0,UINT64_C(64)<<20,16384,0,1,4000,36,36));
    ArmSmmu4KContextConfig pool=*live.configuration();pool.id0=0x4C017E18;pool.id2=0x5511;
    OK(ArmSmmu4KEncodeContext(&pool,&b)==ArmSmmu4KSuccess);
    OK(a.tcr==b.tcr && a.tcr2==b.tcr2 && a.mair0==b.mair0 && a.mair1==b.mair1 && a.cbar==b.cbar && a.cba2r==b.cba2r &&
       a.sctlr==b.sctlr && a.ttbr1==b.ttbr1 && (a.ttbr0>>48)==(b.ttbr0>>48) && a.ttbr0!=b.ttbr0);
    /* the root page is the first of the first chunk; a second preparePaged is refused */
    uint64_t again=0;
    OK(p.vm.preparePaged(config(),&again)==kIOReturnBusy && !again);
    const NativeAdrenoVmPagedStats s=stats(p.vm);
    OK(s.paged && s.table_pages==1 && s.chunks==1 && s.chunk_pages==512 && s.free_pages==511 && !s.records);
    (void)tables.retireAfterQuiescence();(void)tables.release();
    down(p);
}
/* Maps: the kit's leaves from the spans, no SMMU register, one record each; TLB plans of unmaps; the kernel buffer path. */
static void transactions()
{
    Paged p;
    fixture.mode=ScatterUnlessContiguous;
    CHECK(up(p,config())==kIOReturnSuccess);
    /* a kernel buffer as the GPU context maps them: privileged read/write at 0x300000, contiguous */
    NativeAdrenoMemory memptrs;
    CHECK(!memptrs.allocate(4096,40,true,4096));
    uint64_t kh=0;
    OK(p.vm.map(&memptrs,0,0x300000,ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged,0,2,&kh)==kIOReturnSuccess && kh);
    uint64_t refused=1;
    OK(p.vm.map(&memptrs,1,0x400000,ArmSmmu4KRead,0,2,&refused)==kIOReturnBadArgument && !refused);   /* no upper region in paged mode */
    /* a scattered own BO of 300 pages (one span per page) */
    NativeAdrenoMemory bo;
    CHECK(!bo.allocateUser(300*4096,40,300*4096,true) && bo.spanCount()==300);
    uint64_t iova=0,h=0;
    OK(!p.vm.findAddress(0,300*4096,4096,&iova) && iova==0x100000);   /* above the null guard, below the memptrs page */
    OK(!p.vm.findAddress(0,600*4096,4096,&iova) && iova==0x400000);   /* first block boundary past memptrs */
    OK(!p.vm.findAddress(0,2*1024*1024,1<<23,&iova) && iova==0x800000);   /* keep stronger alignment */
    iova=UINT64_C(0x100000000);
    const unsigned reads=model.reads,writes=model.writes;
    OK(clientMap(p.vm,&bo,iova,ArmSmmu4KRead|ArmSmmu4KWrite,&h,true)==kIOReturnSuccess && h);
    OK(model.reads==reads && model.writes==writes);   /* no register touched by a map (W-025) */
    OK(p.vm.objectCount()==2 && p.vm.spanCount()==2 && bo.deviceReferences()==1);
    const ArmSmmu4KPagedAttrs attrs={ArmSmmu4KRead|ArmSmmu4KWrite,0,2};
    bool leaves=true;
    for(size_t i=0;i<300;++i)leaves=leaves && p.vm.pagedLeaf(iova+i*4096)==ArmSmmu4KPagedLeaf(&attrs,bo.spans()[i].physical);
    OK(leaves && !p.vm.pagedLeaf(iova+300*4096) && !p.vm.pagedLeaf(iova-4096));
    OK(p.vm.handleAt(iova+4096*17)==h && !p.vm.handleAt(iova+300*4096) && p.vm.handleAt(0x300000)==kh);
#ifdef ADRENO830_MACOS
    NativeAdrenoVmPlace over{},below{};
    OK(!p.vm.locate(iova+4096*5,&over,&below) && over.handle==h && over.bytes==300*4096 && over.kind==NativeAdrenoVmKindOwn &&
       below.handle==kh);
    OK(p.vm.largestClientHole(iova,UINT64_C(1)<<30)==(UINT64_C(1)<<30)-300*4096);
#endif
    /* overlap with a record, the null guard, the GMEM window, out of the aperture */
    NativeAdrenoMemory two;
    CHECK(!two.allocateUser(2*4096,40,2*4096,true));
    uint64_t h2=0;
    OK(clientMap(p.vm,&two,iova+299*4096,3,&h2,true)==kIOReturnBusy && !h2);
    OK(clientMap(p.vm,&two,0x80000,3,&h2,true)==kIOReturnBadArgument && clientMap(p.vm,&two,0x4000000,3,&h2,true)==kIOReturnBadArgument);
    OK(clientMap(p.vm,&two,(UINT64_C(64)<<30)-4096,3,&h2,true)==kIOReturnBadArgument && two.deviceReferences()==0 && !p.vm.poisoned());
    /* unmap: 300 pages by TLBIVAL with ASID 1, one TLBSYNC; the L3 it emptied waits for the tick */
    model.tlbival.clear();
    const unsigned syncs=model.tlbsync,asids=model.tlbiasid;
    OK(p.vm.unmap(h)==kIOReturnSuccess && model.tlbival.size()==300 && model.tlbival[0]==(uint64_t(1)<<48|(iova>>12)) &&
       model.tlbsync==syncs+1 && model.tlbiasid==asids && model.violations==0 && model.aborts==0);
    OK(!p.vm.pagedLeaf(iova) && p.vm.objectCount()==1 && p.vm.spanCount()==1 && bo.deviceReferences()==0);
    NativeAdrenoVmPagedStats s=stats(p.vm);
    OK(s.unmaps==1 && s.unmap_val==1 && s.unmap_val_pages==300 && s.kept_empty==1 && s.trim_pending==1 && s.table_pages==5);
    /* the tick: the L3 and the L2 above it unlinked, one TLBIASID + TLBSYNC, then the pages are free again */
    const size_t freeBefore=s.free_pages;
    size_t retired=0;
    OK(!p.vm.trimTables(&retired) && retired==2 && model.tlbiasid==asids+1 && model.tlbsync==syncs+2);
    s=stats(p.vm);
    OK(s.table_pages==3 && s.free_pages==freeBefore+2 && s.trim_retired==2 && !s.trim_pending && s.trims==1);
    OK(!p.vm.trimTables(&retired) && !retired && model.tlbiasid==asids+1);   /* nothing pending: no TLB operation */
    /* 600 pages: the ASID */
    NativeAdrenoMemory big;
    CHECK(!big.allocateUser(600*4096,40,600*4096,true));
    OK(clientMap(p.vm,&big,iova,3,&h,true)==kIOReturnSuccess);
    model.tlbival.clear();
    OK(p.vm.unmap(h)==kIOReturnSuccess && model.tlbival.empty() && model.tlbiasid==asids+2);
    OK(!p.vm.trimTables(&retired) && retired==3);   /* two L3s and their L2 */
    /* the audit over a mixed set: a kernel buffer, a scattered BO, an import */
    CHECK(clientMap(p.vm,&bo,iova,3,&h,true)==kIOReturnSuccess);
    NativeAdrenoMemory imp;
    CHECK(!imp.importTask(reinterpret_cast<void *>(2),0x20000000,64*4096,40,64*4096));
    uint64_t hi=0;
    OK(clientMap(p.vm,&imp,iova+UINT64_C(0x10000000),ArmSmmu4KRead,&hi,true)==kIOReturnSuccess);
    ArmSmmu4KPagedAuditResult audit{};
    OK(!p.vm.auditTables(&audit) && audit.why==ArmSmmu4KPagedAuditOk && audit.leaves==1+300+64);
    s=stats(p.vm);
    OK(s.audits==1 && !s.audit_failures && s.records==3);
    char line[200];
    OK(NativeAdrenoPagedLine(0,s,line,sizeof line)>0 && !strcmp(line,"pt mode=paged"));
    OK(NativeAdrenoPagedLine(1,s,line,150)>0 && strstr(line,"pt: tables ") && strlen(line)<150);
    OK(NativeAdrenoPagedLine(2,s,line,150)>0 && strstr(line,"pt2: maps "));
    /* row 4 (perf lane B2b): the hint runs and the chunked backing, only for machdep.piano_gpu_pt (the tick stops at row 3) */
    OK(NativeAdrenoPagedLine(3,s,line,150)>0 && strstr(line,"pt3: records "));
    OK(NativeAdrenoPagedLine(4,s,line,sizeof line)>0 && strstr(line,"pt4: hint runs ") && strlen(line)<150);
    /* W-324 row 5: the 2 MiB block and 64 KiB contiguous-group counters. */
    OK(NativeAdrenoPagedLine(5,s,line,sizeof line)>0 && strstr(line,"pt5: blocks_2m ") && strstr(line,"contig_64k ") &&
       strstr(line,"splits_2m ") && strstr(line,"uncontig_64k ") && strlen(line)<150);
    OK(NativeAdrenoPagedLine(6,s,line,sizeof line)==0);
    CHECK(!p.vm.unmap(h) && !p.vm.unmap(hi) && !p.vm.unmap(kh));
    CHECK(!p.vm.trimTables(&retired));
    CHECK(!bo.release() && !two.release() && !big.release() && !imp.release() && !memptrs.release());
    down(p);
    fixture.mode=Contiguous;
}
/* W-025: a map, a refused map and a map of a recycled IOVA write no SMMU register; the unmap between them is the one sync (its
 * pages' TLBIVAL, or TLBIASID past the page limit, then TLBSYNC), so a recycled IOVA never meets a stale translation. */
static void mapNoTlb()
{
    Paged p;
    CHECK(up(p,config())==kIOReturnSuccess);
    NativeAdrenoMemory bo;
    CHECK(!bo.allocateUser(4*4096,40,4*4096,true));
    uint64_t h=0;
    unsigned asids=model.tlbiasid,syncs=model.tlbsync,writes=model.writes;
    OK(clientMap(p.vm,&bo,UINT64_C(0x100000000),3,&h,true)==kIOReturnSuccess && model.tlbiasid==asids && model.tlbsync==syncs &&
       model.writes==writes);
    NativeAdrenoMemory other;
    CHECK(!other.allocateUser(4096,40,4096,true));
    uint64_t ho=0;
    OK(clientMap(p.vm,&other,UINT64_C(0x100000000),3,&ho,true)==kIOReturnBusy && model.writes==writes && !ho);   /* an overlap */
    OK(!p.vm.unmap(h) && model.tlbsync==syncs+1);   /* the unmap syncs before it returns */
    writes=model.writes;syncs=model.tlbsync;asids=model.tlbiasid;
    OK(clientMap(p.vm,&other,UINT64_C(0x100000000),3,&ho,true)==kIOReturnSuccess && ho && model.writes==writes &&
       model.tlbsync==syncs && model.tlbiasid==asids);   /* the recycled IOVA: nothing pending, nothing sent */
    CHECK(!p.vm.unmap(ho) && !bo.release() && !other.release());
    down(p);
}
/* Reserve, then commit: the table cap and an empty free list whose growth fails are clean NoResources: no leaf, no reference, no
 * poison; the map succeeds once the list can grow. */
static void reserveCommit()
{
    {
        Paged p;
        CHECK(up(p,config(UINT64_C(64)<<30,4))==kIOReturnSuccess);   /* 4 table pages: the root + 3 */
        NativeAdrenoMemory a,b;
        CHECK(!a.allocateUser(4096,40,4096,true) && !b.allocateUser(4096,40,4096,true));
        uint64_t ha=0,hb=0;uint8_t why=0;
        OK(clientMap(p.vm,&a,UINT64_C(0x100000000),3,&ha,true)==kIOReturnSuccess);   /* L2 + L3 */
        OK(clientMap(p.vm,&b,UINT64_C(0x140000000),3,&hb,true,&why)==kIOReturnNoResources && !hb && !b.deviceReferences() &&
           !p.vm.pagedLeaf(UINT64_C(0x140000000)) && !p.vm.poisoned());
        OK(WHY(why,Tables));
        OK(stats(p.vm).refused_tables>=1 && p.vm.objectCount()==1);
        CHECK(!p.vm.unmap(ha) && !p.vm.trimTables());
        OK(clientMap(p.vm,&b,UINT64_C(0x140000000),3,&hb,true)==kIOReturnSuccess);   /* the trimmed pages serve it */
        CHECK(!p.vm.unmap(hb) && !a.release() && !b.release());
        down(p);
    }
    {
        Paged p;
        fixture.contiguous_limit=128*1024;   /* only 128 KiB chunks: 32 pages each */
        CHECK(up(p,config())==kIOReturnSuccess);
        OK(stats(p.vm).chunk_pages==64 && stats(p.vm).chunks==2);   /* preparePaged grew to the spare (64), then took the root */
        const size_t n=240;
        std::vector<NativeAdrenoMemory> bos(n);
        std::vector<uint64_t> handles(n,0);
        for(auto &b:bos)CHECK(!b.allocateUser(4096,40,4096,true));
        size_t mapped=0;IOReturn status=kIOReturnSuccess;
        for(;mapped<n;++mapped) {
            if(mapped==40)fixture.allocation_fail=true;   /* from here no chunk can be had */
            status=clientMap(p.vm,&bos[mapped],UINT64_C(0x100000000)+mapped*(UINT64_C(2)<<20),3,&handles[mapped],true);
            if(status)break;
        }
        fixture.allocation_fail=false;
        const NativeAdrenoVmPagedStats s=stats(p.vm);
        OK(status==kIOReturnNoResources && mapped>40 && mapped<n && !handles[mapped] && !bos[mapped].deviceReferences() &&
           !p.vm.pagedLeaf(UINT64_C(0x100000000)+mapped*(UINT64_C(2)<<20)) && !p.vm.poisoned() && s.grow_failures>=1 &&
           s.grow_retries>=1 && !s.free_pages);
        OK(clientMap(p.vm,&bos[mapped],UINT64_C(0x100000000)+mapped*(UINT64_C(2)<<20),3,&handles[mapped],true)==kIOReturnSuccess);
        for(size_t i=0;i<=mapped;++i)CHECK(!p.vm.unmap(handles[i]));
        for(auto &b:bos)CHECK(!b.release());
        size_t retired=0;
        while(!p.vm.trimTables(&retired) && (retired || stats(p.vm).trim_pending)) {}
        OK(stats(p.vm).table_pages==1 && !stats(p.vm).trim_full);   /* the root alone: 241 neighbouring 2 MiB blocks merged into one range */
        fixture.contiguous_limit=0;
        down(p);
    }
}
/* The same client admits mappings beyond the retired 7168 MiB cap. Sparse host storage models VM pages. */
static void capFreeAdmission()
{
    Paged p;
    CHECK(!up(p,config()));
    constexpr uint64_t GiB=UINT64_C(1)<<30;
    constexpr uint64_t unit=NativeAdrenoMemoryMaxBytes<GiB?NativeAdrenoMemoryMaxBytes:GiB;
    constexpr size_t count=8*GiB/unit;
    NativeAdrenoMemory bos[count];
    uint64_t handles[count]{};
    fixture.sparse_pageable=true;
    for(size_t i=0;i<count;++i) {
        CHECK(!bos[i].allocateUser(unit,36,unit,true));
        CHECK(!clientMap(p.vm,&bos[i],GiB+i*unit,3,&handles[i],false));
    }
    fixture.sparse_pageable=false;
    OK(stats(p.vm).mapped==8*GiB && !p.vm.poisoned());
    for(size_t i=0;i<count;++i)CHECK(!p.vm.unmap(handles[i]) && !bos[i].release());
    CHECK(!p.vm.trimTables());
    down(p);
}

static void connectionResidency()
{
    Paged p;
    auto aperture=config(UINT64_C(512)<<30);
    aperture.input_bits=39;
    CHECK(!up(p,aperture));
    NativeAdrenoUserClient client;
    NativeAdrenoUserClient peer;
    FakeCp gpu;
    NativeAdrenoSubmit submit;
    std::vector<uint32_t> packets(NativeAdrenoSubmitReplayStoreWords);
    const NativeAdrenoRingClock clock{nullptr,[](void *) {return uint64_t(0);},[](void *) {return 0;}};
    p.vm.setFenceSource(&submit.line());
    CHECK(!submit.attach(&p.vm,&gpu.rings) && !submit.attachReplayStore(packets.data(),packets.size()));
    CHECK(!client.open(NativeAdrenoAbiVersion,&p.vm,&submit,InputBits,36,NativeAdrenoClientMinObjects));
    CHECK(!peer.open(NativeAdrenoAbiVersion,&p.vm,&submit,InputBits,36,NativeAdrenoClientMinObjects));
    constexpr uint64_t base=UINT64_C(0x7d00000000),page=4096;
    CHECK(!client.setScope(0,base,16*page));
    constexpr uint64_t peerBase=base+16*page;
    CHECK(!peer.setScope(NativeAdrenoAbiMaxQueues,peerBase,16*page));
    auto make=[&](NativeAdrenoUserClient &owner,uint64_t iova) {
        NativeAdrenoAbiBoAlloc request{page,12,0};
        NativeAdrenoAbiBoAllocReply reply{};
        CHECK(!owner.allocBo(&request,&reply,&clock));
        NativeAdrenoAbiBoMap map{reply.handle,iova,3,0,2,0};
        NativeAdrenoAbiBoMapReply result{};
        CHECK(!owner.mapBo(&map,&result) && result.iova==iova);
        return reply.handle;
    };
    const uint64_t used=make(client,base),cpu=make(client,base+page);
    const uint64_t display=make(client,base+2*page),idle=make(client,base+3*page);
    const uint64_t peerBo=make(peer,peerBase);
    auto *gpuMemory=client.memoryOf(used);
    auto *gpuDescriptor=gpuMemory->retainVmCpuDescriptor();
    CHECK(gpuDescriptor);
    gpuDescriptor->release();
    static_cast<uint8_t *>(gpuDescriptor->raw)[32]=0x93;
    NativeAdrenoAbiBoCpuMap cpuMap{cpu};
    NativeAdrenoAbiBoCpuMapReply cpuView{};
    CHECK(!client.cpuMap(&cpuMap,&cpuView));
    CHECK(client.memoryOf(display)->displayLease().begin());
    NativeAdrenoAbiBoSetPurgeable purgeInFlight{idle,NativeAdrenoPurgeableVolatile,0};
    NativeAdrenoAbiBoSetPurgeableReply refused{};
    NativeAdrenoAbiBoFree freeInFlight{idle};
    // An admitted Submit can drop the connection lock for a retry before it publishes any job.
    client.submitBegin();
    OK(!submit.outstanding());
    const unsigned retrySyncs=model.tlbsync;
    client.reclaim(false);
    OK(client.dispatch(NativeAdrenoMethodBoSetPurgeable,&purgeInFlight,sizeof purgeInFlight,
        &refused,sizeof refused,&clock)==kIOReturnBusy && !refused.previous_state);
    OK(client.freeBo(&freeInFlight)==kIOReturnBusy && p.vm.pagedLeaf(base+3*page) && model.tlbsync==retrySyncs);
    client.submitEnd();
    NativeAdrenoSubmitCommands job{};
    job.buffer_count=1;
    job.buffers[0]={used,base,16}; // idle is an unlisted BO of the same connection.
    NativeAdrenoAbiSubmitReply jr{};
    CHECK(!client.submit(&job,&jr,&clock));
    const unsigned before=fixture.completed,syncs=model.tlbsync,asids=model.tlbiasid;
    client.reclaim(false);
    OK(fixture.completed==before && p.vm.pagedLeaf(base+3*page) && model.tlbsync==syncs);
    OK(client.dispatch(NativeAdrenoMethodBoSetPurgeable,&purgeInFlight,sizeof purgeInFlight,
        &refused,sizeof refused,&clock)==kIOReturnBusy && !refused.previous_state);
    // An IB can reach another BO by descriptor or device address. The cache's
    // fallback free must enforce the same fence as the refused purge.
    OK(client.freeBo(&freeInFlight)==kIOReturnBusy && client.memoryOf(idle) &&
        fixture.completed==before && p.vm.pagedLeaf(base+3*page) && model.tlbsync==syncs);
    // A failed map can still roll back an allocation that never published an IOVA.
    NativeAdrenoAbiBoAlloc unpublishedRequest{page,12,0};
    NativeAdrenoAbiBoAllocReply unpublished{};
    CHECK(!client.allocBo(&unpublishedRequest,&unpublished,&clock));
    NativeAdrenoAbiBoFree rollback{unpublished.handle};
    OK(!client.freeBo(&rollback));
    NativeAdrenoAbiBoFree peerFree{peerBo};
    OK(!peer.freeBo(&peerFree) && !p.vm.pagedLeaf(peerBase) && p.vm.pagedLeaf(base+3*page));
    const unsigned afterRollback=fixture.completed;
    const unsigned afterPeerSyncs=model.tlbsync;
    CHECK(jobsDone(gpu,submit,uint32_t(jr.fence)));
    client.reclaim(false);
    OK(fixture.completed==afterRollback+2 && model.tlbsync==afterPeerSyncs+1 && model.tlbiasid==asids+1);
    OK(!p.vm.pagedLeaf(base) && !p.vm.pagedLeaf(base+3*page));
    OK(p.vm.pagedLeaf(base+page) && p.vm.pagedLeaf(base+2*page));
    OK(!p.vm.auditTables());

    gpuDescriptor->physical_base+=0x100000;
    const auto prepared=fixture.prepared;
    fixture.prepare_fail=true;
    OK(client.submit(&job,&jr,&clock)==kIOReturnIOError && !jr.fence && !p.vm.pagedLeaf(base));
    fixture.prepare_fail=false;
    OK(!client.submit(&job,&jr,&clock) && fixture.prepared==prepared+3);
    OK((p.vm.pagedLeaf(base)&UINT64_C(0x0000fffffffff000))==gpuDescriptor->physical_base &&
        static_cast<uint8_t *>(gpuDescriptor->raw)[32]==0x93 && p.vm.pagedLeaf(base+3*page));
    CHECK(jobsDone(gpu,submit,uint32_t(jr.fence)));

    auto setPurge=[&](uint64_t handle,uint32_t state,NativeAdrenoAbiBoSetPurgeableReply &result) {
        NativeAdrenoAbiBoSetPurgeable change{handle,state,0};
        return client.dispatch(NativeAdrenoMethodBoSetPurgeable,&change,sizeof change,&result,sizeof result,&clock);
    };
    NativeAdrenoAbiBoSetPurgeableReply state{};
    OK(setPurge(cpu,NativeAdrenoPurgeableVolatile,state)==kIOReturnBusy && !state.previous_state);
    OK(setPurge(display,NativeAdrenoPurgeableEmpty,state)==kIOReturnBusy);
    OK(!setPurge(idle,NativeAdrenoPurgeableVolatile,state) && state.previous_state==NativeAdrenoPurgeableNonVolatile);
    NativeAdrenoAbiBoCpuMap volatileMap{idle};
    NativeAdrenoAbiBoCpuMapReply volatileView{};
    OK(client.cpuMap(&volatileMap,&volatileView)==kIOReturnNotReady);
    NativeAdrenoAbiBoAlloc request{page,12,0};
    NativeAdrenoAbiBoAllocReply spare{};
    CHECK(!client.allocBo(&request,&spare,&clock));
    NativeAdrenoAbiBoMap overlap{spare.handle,base+3*page,3,0,2,0};
    NativeAdrenoAbiBoMapReply mapped{};
    OK(client.mapBo(&overlap,&mapped)==kIOReturnBusy && !mapped.iova);
    client.reclaim(true);
    OK(!setPurge(idle,NativeAdrenoPurgeableNonVolatile,state) && state.previous_state==NativeAdrenoPurgeableEmpty);
    overlap.iova=base+4*page;
    OK(!client.mapBo(&overlap,&mapped) && p.vm.pagedLeaf(base+3*page));
    /* review P1: a chunked BO on this connection. The two states that change nothing succeed and report NonVolatile (the connection
     * advertises purgeability, so the selector must not fail there); Volatile and Empty are unsupported, and the answer comes before
     * the park that used to say kIOReturnBusy - a chunk is wired by the kernel, its pages never go back. */
    const NativeAdrenoAbiBoAlloc chunkedRequest{64*1024,16,0};
    NativeAdrenoAbiBoAllocReply chunked{};
    CHECK(!client.allocBo(&chunkedRequest,&chunked,&clock));
    auto *chunkedBo=client.memoryOf(chunked.handle);
    CHECK(chunkedBo && chunkedBo->chunked() && chunkedBo->chunkCount()==1 && chunkedBo->unmapped() && !chunkedBo->purgeable());
    OK(setPurge(chunked.handle,NativeAdrenoPurgeableKeepCurrent,state)==kIOReturnSuccess &&
       state.previous_state==NativeAdrenoPurgeableNonVolatile);
    OK(setPurge(chunked.handle,NativeAdrenoPurgeableNonVolatile,state)==kIOReturnSuccess &&
       state.previous_state==NativeAdrenoPurgeableNonVolatile && !chunkedBo->volatileBacking() && !chunkedBo->quarantined());
    OK(setPurge(chunked.handle,NativeAdrenoPurgeableVolatile,state)==kIOReturnUnsupported);
    OK(setPurge(chunked.handle,NativeAdrenoPurgeableEmpty,state)==kIOReturnUnsupported);
    NativeAdrenoAbiBoFree chunkedFree{chunked.handle};
    CHECK(!client.freeBo(&chunkedFree));
    NativeAdrenoAbiBoCpuUnmap cpuUnmap{cpu,cpuView.token,0};
    CHECK(!client.cpuUnmap(&cpuUnmap));
    client.memoryOf(display)->displayLease().end();
    CHECK(!client.releaseAll(&clock,0) && !peer.releaseAll(&clock,0) && !submit.detach());
    down(p);
}
/* A failed parking invalidation faults the streams and keeps the BO wired. */
static void parkSyncFailure()
{
    Paged p;
    CHECK(!up(p,config()));
    NativeAdrenoMemory bo;
    CHECK(!bo.allocateUser(4096,36,4096,true));
    uint64_t handle=0;
    CHECK(!clientMap(p.vm,&bo,0x20000000,3,&handle,false));
    const unsigned completed=fixture.completed;
    prog.tlb_limit=prog.tlb_reads=1;
    const auto one=[](void *cookie,size_t &index) -> uint64_t {
        return index++?0:*static_cast<uint64_t *>(cookie);
    };
    OK(p.vm.unmapForPark(&handle,one)==kIOReturnIOError && p.vm.poisoned() && prog.faults==1);
    OK(bo.quarantined() && bo.deviceReferences()==1 && fixture.completed==completed);
    OK(bo.park()==kIOReturnBusy && bo.release()==kIOReturnBusy && fixture.completed==completed);
    scrap();
}

/* UniXNU-piano (perf lane B2b): a Direct BO backed by contiguous 64 KiB chunks maps as hinted runs - every leaf of a 64 KiB block
 * carries the contiguous hint (one TLB entry for 16 leaves), the unmap takes the whole block and invalidates all 32 pages, and a BO
 * below 64 KiB keeps plain leaves with nothing counted. */
static void chunkedHintRuns()
{
    Paged p;
    fixture.mode=Contiguous;   /* the table chunks contiguous, as the programmer's own backing */
    CHECK(up(p,config())==kIOReturnSuccess);
    NativeAdrenoMemory bo;
    /* The double hands out the physicals it is told, ignoring the mask; rounding the counter up to a 64 KiB block is what the
     * driver's align mask asks of the tablet's allocator. */
    fixture.next_physical=(fixture.next_physical+ArmSmmu4KHintBytes-1)&~(ArmSmmu4KHintBytes-1);
    CHECK(!bo.allocateChunked(128*1024,40,128*1024,true));
    OK(bo.chunked() && bo.chunkCount()==2 && bo.spanCount()==2 && bo.spans()[0].bytes==65536 &&
       !(bo.spans()[0].physical&(ArmSmmu4KHintBytes-1)) && !(bo.spans()[1].physical&(ArmSmmu4KHintBytes-1)));
    const uint64_t iova=UINT64_C(0x100000000);
    const NativeAdrenoVmPagedStats before=stats(p.vm);
    uint64_t h=0;
    CHECK(clientMap(p.vm,&bo,iova,3,&h,true)==kIOReturnSuccess && h);
    const NativeAdrenoVmPagedStats after=stats(p.vm);
    OK(after.hint_runs==before.hint_runs+2 && after.hint_fallbacks==before.hint_fallbacks && after.leaves==before.leaves+32 &&
       after.contig_64k==before.contig_64k+2);
    const ArmSmmu4KPagedAttrs attrs={3,0,2};
    bool hinted=true;
    for(size_t i=0;i<32;++i) {
        const uint64_t physical=bo.spans()[i/16].physical+(i%16)*4096;
        hinted=hinted && p.vm.pagedLeaf(iova+i*4096)==(ArmSmmu4KPagedLeaf(&attrs,physical)|ArmSmmu4KContiguous);
    }
    OK(hinted && p.vm.pagedLeaf(iova+32*4096)==0 && !p.vm.pagedLeaf(iova-4096));
    model.tlbival.clear();
    OK(!p.vm.unmap(h) && !p.vm.pagedLeaf(iova) && !p.vm.pagedLeaf(iova+31*4096) &&
       model.tlbival.size()==32);   /* every page of both hinted blocks goes with the block */
    const NativeAdrenoVmPagedStats gone=stats(p.vm);
    OK(gone.hint_runs==after.hint_runs && gone.hint_fallbacks==after.hint_fallbacks && gone.leaves==after.leaves-32);
    const unsigned completed=fixture.completed,released=fixture.released;
    OK(!bo.release() && !bo.chunked() && fixture.completed==completed+2 && fixture.released==released+2);
    /* Below 64 KiB: nothing is chunked, nothing is hinted, nothing is counted. */
    NativeAdrenoMemory small;
    CHECK(!small.allocateUser(4096,40,4096,true));
    uint64_t hs=0;
    const NativeAdrenoVmPagedStats quiet=stats(p.vm);
    CHECK(clientMap(p.vm,&small,iova,3,&hs,true)==kIOReturnSuccess);
    OK(stats(p.vm).hint_runs==quiet.hint_runs && stats(p.vm).hint_fallbacks==quiet.hint_fallbacks &&
       p.vm.pagedLeaf(iova)==ArmSmmu4KPagedLeaf(&attrs,small.spans()[0].physical) &&
       !(p.vm.pagedLeaf(iova)&ArmSmmu4KContiguous));
    OK(!p.vm.unmap(hs) && !small.release());
    down(p);
}

/* W-324: a 2 MiB aligned, physically contiguous BO maps as one level-2 block descriptor; unmap removes it with all-levels TLBIVA
 * (512 pages, ASID 1) because TLBIVAL is leaf-only; blocks, leaves and TLBIVA counts are readable in pagedStats/pt5; the same
 * BO mapped at two IOVAs keeps two device references and one block survives the other's unmap; another attribute class after
 * unmap makes a block with that class's bits. */
static void blockMapping()
{
    Paged p;
    fixture.mode=Contiguous;
    CHECK(up(p,config())==kIOReturnSuccess);
    const uint64_t block=ArmSmmu4KBlockBytes;
    fixture.next_physical=(fixture.next_physical+block-1)&~(block-1);
    NativeAdrenoMemory bo;
    CHECK(!bo.allocateUser(block,40,block,true));
    OK(bo.spanCount()==1 && bo.spans()[0].bytes==block && !(bo.spans()[0].physical&(block-1)));
    const uint64_t iova=UINT64_C(0x200000000);   /* 8 GiB, 2 MiB aligned */
    const NativeAdrenoVmPagedStats before=stats(p.vm);
    uint64_t h=0;
    CHECK(clientMap(p.vm,&bo,iova,3,&h,true)==kIOReturnSuccess && h);
    const NativeAdrenoVmPagedStats after=stats(p.vm);
    const ArmSmmu4KPagedAttrs rw={3,0,2};
    const uint64_t blockDesc=ArmSmmu4KPagedBlock(&rw,bo.spans()[0].physical);
    OK((blockDesc&3u)==1u && after.blocks_2m==before.blocks_2m+1 && after.leaves==before.leaves+512 &&
       after.splits_2m==before.splits_2m && after.uncontig_64k==before.uncontig_64k &&
       p.vm.pagedLeaf(iova)==blockDesc && p.vm.pagedLeaf(iova+block-4096)==blockDesc);
    ArmSmmu4KPagedAuditResult audit{};
    OK(!p.vm.auditTables(&audit) && audit.why==ArmSmmu4KPagedAuditOk && audit.leaves==512);
    model.tlbival.clear();model.tlbiva.clear();
    const unsigned syncs=model.tlbsync,asids=model.tlbiasid;
    OK(!p.vm.unmap(h) && !p.vm.pagedLeaf(iova) && model.tlbival.empty() && model.tlbiva.size()==512 &&
       model.tlbiva[0]==((UINT64_C(1)<<48)|(iova>>12)) &&
       model.tlbiva[511]==((UINT64_C(1)<<48)|((iova>>12)+511)) &&
       model.tlbsync==syncs+1 && model.tlbiasid==asids && model.violations==0 && model.aborts==0);
    size_t retired=0;
    OK(!p.vm.trimTables(&retired) && retired==1);
    /* Two mappings of the same BO: two device references; unmapping one leaves the other block and one reference. */
    uint64_t h1=0,h2=0;
    OK(clientMap(p.vm,&bo,iova+2*block,3,&h1,true)==kIOReturnSuccess && h1);
    OK(clientMap(p.vm,&bo,iova+4*block,3,&h2,true)==kIOReturnSuccess && h2);
    OK(bo.deviceReferences()==2 && p.vm.pagedLeaf(iova+2*block)==blockDesc && p.vm.pagedLeaf(iova+4*block)==blockDesc);
    OK(!p.vm.unmap(h1) && bo.deviceReferences()==1 && !p.vm.pagedLeaf(iova+2*block) &&
       p.vm.pagedLeaf(iova+4*block)==blockDesc);
    OK(!p.vm.unmap(h2) && bo.deviceReferences()==0 && !p.vm.trimTables(&retired) && retired==1);
    /* Another attribute class: read-only leaves a block descriptor with the read-only class bits. */
    const ArmSmmu4KPagedAttrs ro={ArmSmmu4KRead,0,2};
    uint64_t h3=0;
    OK(clientMap(p.vm,&bo,iova+6*block,ArmSmmu4KRead,&h3,true)==kIOReturnSuccess && h3);
    OK(p.vm.pagedLeaf(iova+6*block)==ArmSmmu4KPagedBlock(&ro,bo.spans()[0].physical) &&
       stats(p.vm).blocks_2m==after.blocks_2m+3);
    OK(!p.vm.unmap(h3) && bo.deviceReferences()==0 && !p.vm.trimTables(&retired));
    char line[200];
    OK(NativeAdrenoPagedLine(5,stats(p.vm),line,sizeof line)>0 && strstr(line,"pt5: blocks_2m 4 "));
    const unsigned completed=fixture.completed,released=fixture.released;
    OK(!bo.release() && fixture.completed==completed+1 && fixture.released==released+1);
    down(p);
    fixture.mode=Contiguous;
}

/* The tick's trim releases only after its TLBSYNC: a sync that fails poisons the VM and keeps every unlinked page; the streams fault. */
static void trimOrder()
{
    Paged p;
    CHECK(up(p,config())==kIOReturnSuccess);
    NativeAdrenoMemory bo;
    CHECK(!bo.allocateUser(4096,40,4096,true));
    uint64_t h=0;
    CHECK(clientMap(p.vm,&bo,UINT64_C(0x100000000),3,&h,true)==kIOReturnSuccess && !p.vm.unmap(h));
    const NativeAdrenoVmPagedStats before=stats(p.vm);
    prog.tlb_reads=0;prog.tlb_limit=1;   /* the trim's TLBSYNC never completes */
    OK(p.vm.trimTables()==kIOReturnIOError && p.vm.poisoned() && prog.faults==1);
    const NativeAdrenoVmPagedStats after=stats(p.vm);
    OK(after.free_pages==before.free_pages && !after.trim_retired && after.poisoned);   /* unlinked, never given back */
    OK(clientMap(p.vm,&bo,UINT64_C(0x100000000),3,&h,true)==kIOReturnNotReady);
    prog.tlb_limit=0;
    OK(!bo.release() && p.vm.detach()==kIOReturnBusy && p.vm.releasePaged()==kIOReturnBusy);   /* nothing is given back */
    scrap();
}
/* P1b: one tick's trim stops once its budget is spent and the next tick goes on; neighbouring unmaps share a 2 MiB-block range;
 * more pending ranges than slots start a sweep that also resumes tick by tick. */
static uint64_t fakeUs;
static uint64_t fakeClock() {return fakeUs+=100;}   /* every reading 100 us later */
static void trimBudget()
{
    Paged p;
    CHECK(up(p,config())==kIOReturnSuccess);
    /* 100 one-page BOs in one 2 MiB block, unmapped: one pending range */
    std::vector<NativeAdrenoMemory> small(100);
    std::vector<uint64_t> hs(100,0);
    for(size_t i=0;i<100;++i) {CHECK(!small[i].allocateUser(4096,40,4096,true));CHECK(!clientMap(p.vm,&small[i],UINT64_C(0x100000000)+i*4096,3,&hs[i],true));}
    for(size_t i=0;i<100;++i)CHECK(!p.vm.unmap(hs[i]) && !small[i].release());
    OK(stats(p.vm).trim_pending==1);
    size_t r=0;
    OK(!p.vm.trimTables(&r) && r==2 && !stats(p.vm).trim_pending);
    /* 600 BOs in 600 separate 2 MiB blocks spread over 75 GiB-slots... the slots overflow: a sweep */
    const size_t n=600;
    std::vector<NativeAdrenoMemory> bos(n);
    std::vector<uint64_t> h(n,0);
    for(size_t i=0;i<n;++i) {
        CHECK(!bos[i].allocateUser(4096,40,4096,true));
        CHECK(!clientMap(p.vm,&bos[i],UINT64_C(0x100000000)+uint64_t(i)*(UINT64_C(64)<<20),3,&h[i],true));
    }
    for(size_t i=0;i<n;i+=2)CHECK(!p.vm.unmap(h[i]));   /* every other one: no two neighbours */
    for(size_t i=1;i<n;i+=2)CHECK(!p.vm.unmap(h[i]));
    for(auto &b:bos)CHECK(!b.release());
    NativeAdrenoVmPagedStats s=stats(p.vm);
    OK(s.trim_pending==UINT64_MAX && s.trim_full==1);   /* sweeping */
    native_adreno_vm_now_us=fakeClock;fakeUs=0;
    size_t ticks=0,total=0;
    while(!p.vm.trimTables(&r) && (r || stats(p.vm).trim_pending)) {++ticks;total+=r;CHECK(ticks<10000);}
    native_adreno_vm_now_us=nullptr;
    s=stats(p.vm);
    /* Up to the end of the highest BO ever mapped, in 128 MiB slices, at most 5 slices a tick (100 us a reading, 500 us budget): the
     * empty address space above it costs nothing (64 GiB here, 256 TiB on macOS). Every table is back: only the root is left. */
    const size_t slices=((UINT64_C(4)<<30)+(n-1)*(UINT64_C(64)<<20)+4096+NativeAdrenoVmPagedTrimSlice-1)/NativeAdrenoVmPagedTrimSlice;
    OK(ticks>=slices/5 && ticks<=slices && total>=n && s.table_pages==1 && s.trim_us_max<=600 && !s.trim_pending);
    down(p);
}
/* UniXNU-piano (2026-12-11, bounded indirect retirement; the adversarial review's P1.1). The rig of connectionResidency with the
 * CP driven by hand. Two connections of range 0 (the render
 * server's), each in a window of its own inside one 16 MiB span. */
struct Pipeline {
    static constexpr uint64_t page=4096,span=UINT64_C(1)<<24;
    Paged p;
    NativeAdrenoUserClient client,peer;
    FakeCp gpu;
    NativeAdrenoSubmit submit;
    std::vector<uint32_t> packets=std::vector<uint32_t>(NativeAdrenoSubmitReplayStoreWords);
    const NativeAdrenoRingClock clock{nullptr,[](void *) {return uint64_t(0);},[](void *) {return 0;}};
    unsigned pending=0;   /* jobs submitted and not completed: those executing */
    struct Job {uint32_t fence;};
    /* What the rings hold: it moves with every word written to one of them. */
    uint32_t written() const {uint32_t all=0;for(unsigned ring=0;ring<A830Rings::Count;++ring)all+=gpu.rings[ring].writeIndex();return all;}
    explicit Pipeline(uint64_t base,uint64_t window,size_t objects=NativeAdrenoClientMinObjects,
                      size_t peerObjects=NativeAdrenoClientMinObjects,uint64_t peerBytes=page) {
        auto aperture=config(UINT64_C(1)<<InputBits);
        aperture.input_bits=InputBits;
        CHECK(!up(p,aperture));
        p.vm.setFenceSource(&submit.line());
        CHECK(!submit.attach(&p.vm,&gpu.rings) && !submit.attachReplayStore(packets.data(),packets.size()));
        CHECK(!client.open(NativeAdrenoAbiVersion,&p.vm,&submit,InputBits,36,objects));
        CHECK(!peer.open(NativeAdrenoAbiVersion,&p.vm,&submit,InputBits,36,peerObjects));
        CHECK(!client.setScope(0,base,window) && !peer.setScope(0,base+std::max(span-page,window),peerBytes));
    }
    uint64_t make(NativeAdrenoUserClient &who,uint64_t iova) {
        NativeAdrenoAbiBoAlloc request{page,12,0};
        NativeAdrenoAbiBoAllocReply reply{};
        CHECK(!who.allocBo(&request,&reply,&clock));
        NativeAdrenoAbiBoMap map{reply.handle,iova,3,0,2,0};
        NativeAdrenoAbiBoMapReply result{};
        CHECK(!who.mapBo(&map,&result) && result.iova==iova);
        return reply.handle;
    }
    Job job(NativeAdrenoUserClient &who,uint64_t ib,uint64_t at) {
        NativeAdrenoSubmitCommands request{};
        request.buffer_count=1;
        request.buffers[0]={ib,at,16};
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(!who.submit(&request,&reply,&clock) && reply.fence);
        ++pending;
        return {uint32_t(reply.fence)};
    }
    void complete(const Job &j) {CHECK(jobsDone(gpu,submit,j.fence));--pending;}
    IOReturn free(NativeAdrenoUserClient &who,uint64_t handle) {NativeAdrenoAbiBoFree request{handle};return who.freeBo(&request);}
    IOReturn purge(uint64_t handle,uint32_t state,uint32_t *previous) {
        NativeAdrenoAbiBoSetPurgeable change{handle,state,0};
        NativeAdrenoAbiBoSetPurgeableReply reply{};
        const IOReturn status=client.dispatch(NativeAdrenoMethodBoSetPurgeable,&change,sizeof change,&reply,sizeof reply,&clock);
        if(previous)*previous=reply.previous_state;
        return status;
    }
};

/* W-356: use the real client and inspect both ends of every block and every fallback leaf. Only 64 KiB runs are asked for
 * (W-412); the fixture puts them side by side (Adjacent), apart (Groups), refuses all (Pages) or the fourth (Miss). */
static void largeClientBuffers()
{
    constexpr size_t block=ArmSmmu4KBlockBytes,group=ArmSmmu4KHintBytes;
    enum Mode {Adjacent,Groups,Pages,Miss};
    const auto exercise=[](size_t bytes,Mode mode,size_t blocks,size_t hints) {
        fixture.mode=ScatterUnlessContiguous;
        fixture.next_physical=0x30001000;  // requests must supply the physical alignment
        Pipeline q(0x100000,UINT64_C(2)<<30);
        auto &vm=q.p.vm;
        const auto before=stats(vm);
        const auto live=native_adreno_chunk_live;
        const unsigned views=fixture.multi_live,created=fixture.created,released=fixture.released,
                       prepared=fixture.prepared,completed=fixture.completed;
        uint64_t address=0;
        CHECK(!vm.findAddress(0,bytes,4096,&address) && !(address&(block-1)));
        static unsigned asked;
        static Mode now;
        asked=0;now=mode;
        native_adreno_contig_backoff[0]=0;
        fixture.contiguous_limit=mode==Pages?4096:0;
        fixture.allocation_hook=[](unsigned options,size_t n) {
            if(!(options&kIOMemoryPhysicallyContiguous))return;
            CHECK(n==group);
            if(now==Adjacent)fixture.next_physical=0x40000000+asked*group;
            if(++asked==4 && now==Miss)fixture.allocation_fail_count=1;
        };
        NativeAdrenoAbiBoAlloc request{bytes,16,0};
        NativeAdrenoAbiBoAllocReply reply{};
        CHECK(!q.client.allocBo(&request,&reply,&q.clock) && reply.handle);
        fixture.allocation_hook=nullptr;fixture.contiguous_limit=0;
        const auto *bo=q.client.memoryOf(reply.handle);
        OK(bo && bo->bytes()==bytes && bo->chunked()==(mode!=Pages) &&
           asked==(mode==Pages?1u:mode==Miss?4u:bytes/group) &&
           bool(native_adreno_contig_backoff[0])==(mode==Pages || mode==Miss));
        if(mode==Pages) {
            OK(bo->spanCount()==bytes/4096 && bo->parkable() && native_adreno_chunk_live==live);
        } else {
            const auto *view=bo->partsView();
            OK(view && view->getLength()==bytes && view->parts.size()==bytes/group &&
               bo->chunkCount()==view->parts.size() && native_adreno_chunk_live==live+bytes);
            for(auto *part:view->parts) {
                CHECK(part->references==2 && !static_cast<uint8_t *>(part->raw)[0] &&
                      !static_cast<uint8_t *>(part->raw)[part->bytes-1]);
                if(part->contiguous)CHECK(part->mask==((UINT64_C(1)<<36)-part->bytes));
            }
        }
        const unsigned allocated=fixture.created-created, wired=fixture.prepared-prepared;
        const unsigned discarded=fixture.released-released, unwired=fixture.completed-completed;
        NativeAdrenoAbiBoMap map{reply.handle,address,3,0,2,0};
        NativeAdrenoAbiBoMapReply mapped{};
        CHECK(!q.client.mapBo(&map,&mapped) && mapped.iova==address);
        const auto after=stats(vm);
        OK(after.blocks_2m-before.blocks_2m==blocks && after.contig_64k-before.contig_64k==hints &&
           after.leaves-before.leaves==bytes/4096 && !vm.auditTables());
        for(size_t off=0;off<bytes;) {
            const auto entry=vm.pagedLeaf(address+off);
            if(mode==Adjacent) {
                CHECK((entry&3)==1 && vm.pagedLeaf(address+off+block-4096)==entry);
                off+=block;
            } else {
                const bool hinted=mode==Groups || (mode==Miss && off/group<3);
                CHECK((entry&3)==3 && bool(entry&ArmSmmu4KContiguous)==hinted);
                off+=4096;
            }
        }
        if(mode==Miss) {
            NativeAdrenoAbiBoCpuMap cpu{reply.handle};
            NativeAdrenoAbiBoCpuMapReply lease{};
            CHECK(!q.client.cpuMap(&cpu,&lease) && lease.bytes==bytes);
            const auto *view=bo->partsView();
            auto *ptr=static_cast<uint8_t *>(view->mapWiredParts());
            CHECK(ptr && q.free(q.client,reply.handle)==kIOReturnBusy);
            ptr[group-1]=42;ptr[group]=37;
            OK(static_cast<uint8_t *>(view->parts[0]->raw)[group-1]==42 &&
               static_cast<uint8_t *>(view->parts[1]->raw)[0]==37 && view->mapWiredParts()==ptr);
            NativeAdrenoAbiBoCpuUnmap unmap{reply.handle,lease.token,0};
            CHECK(!q.client.cpuUnmap(&unmap));
        }
        const unsigned freeing=fixture.released,completing=fixture.completed;
        OK(!q.free(q.client,reply.handle) && !vm.pagedLeaf(address) && !vm.pagedLeaf(address+bytes-4096) &&
           !vm.objectCount() && !vm.auditTables() && fixture.multi_live==views && native_adreno_chunk_live==live &&
           fixture.released-freeing==allocated-discarded && fixture.completed-completing==wired-unwired);
        CHECK(!q.client.releaseAll(&q.clock,0) && !q.peer.releaseAll(&q.clock,0) && !q.submit.detach());
        down(q.p);
        std::printf("PASS: BoAlloc %zu MiB, %zu L2 blocks, %zu hinted groups, balanced BoFree\n",bytes>>20,blocks,hints);
    };
    exercise(32u<<20,Adjacent,16,0);
    exercise(32u<<20,Groups,0,512);
    exercise(32u<<20,Pages,0,0);
    exercise(3*block,Miss,0,3);
    native_adreno_contig_backoff[0]=0;
}

/* W-412: a failed search for a physical run scans all of memory three times (0.24 s on the tablet). WindowServer's 54 MB render
 * targets asked for one at every 2 MiB: 27 misses, 5.8 s per allocation. On memory without a run any number of BOs may cost
 * one search per backoff window, and 2 MiB is never asked for. */
static void failedRunSearches()
{
    fixture.mode=ScatterUnlessContiguous;
    Pipeline q(0x100000,UINT64_C(2)<<30);
    native_adreno_contig_backoff[0]=0;
    static unsigned searches;static size_t largest;
    searches=0;largest=0;
    fixture.contiguous_limit=4096;
    fixture.allocation_hook=[](unsigned options,size_t n) {
        if(!(options&kIOMemoryPhysicallyContiguous))return;
        ++searches;largest=n>largest?n:largest;
    };
    uint64_t handles[8]={};
    unsigned made=0;
    const auto take=[&](size_t bytes,uint32_t align) {
        NativeAdrenoAbiBoAlloc request{bytes,align,0};
        NativeAdrenoAbiBoAllocReply reply{};
        CHECK(!q.client.allocBo(&request,&reply,&q.clock) && reply.handle);
        handles[made++]=reply.handle;
    };
    for(unsigned i=0;i<2;++i) {take(54u<<20,12);take(54u<<20,21);}   /* render targets: the page list, whatever the alignment */
    OK(!searches);
    for(unsigned i=0;i<4;++i)take(2u<<20,21);                        /* the engine's slabs */
    fixture.allocation_hook=nullptr;fixture.contiguous_limit=0;
    OK(searches==1 && largest==NativeAdrenoChunkBytes);
    for(const auto handle:handles)CHECK(!q.free(q.client,handle));
    native_adreno_contig_backoff[0]=0;
    CHECK(!q.client.releaseAll(&q.clock,0) && !q.peer.releaseAll(&q.clock,0) && !q.submit.detach());
    down(q.p);
    std::puts("PASS: on memory without a run 54 MiB BOs cost no search and four slabs one of 64 KiB");
}

/* Exercise the same level and pending-shortage state as the publish callback.
 * Also interrupt a reservation after a successful run and just before scattered wiring. */
static void pressureFallback()
{
    constexpr size_t block=NativeAdrenoBlockBytes;
    fixture.mode=ScatterUnlessContiguous;
    Pipeline q(0x100000,UINT64_C(2)<<30);
    NativeAdrenoGpuBudget budget{};
    budget.init(UINT64_C(16)<<30);
    q.client.setGpuBudget(&budget,false);
    q.client.setOwnerTask(&q);
    const auto live=native_adreno_chunk_live,owned=native_adreno_ownership[0];
    const unsigned refs=fixture.task_references,puts=fixture.task_deallocates,views=fixture.multi_live;
    enum Mode {Warning,Urgent,Critical,Shortage,DuringBlocks,BeforeScatter};
    static Mode mode;
    static unsigned attempts;
    for(Mode test:{Warning,Urgent,Critical,Shortage,DuringBlocks,BeforeScatter}) {
        mode=test;attempts=0;native_adreno_contig_backoff[0]=0;
        const size_t bytes=test==Warning?32u<<20:2*block;
        const unsigned created=fixture.created,released=fixture.released,prepared=fixture.prepared,completed=fixture.completed;
        native_adreno_pressure.note(test==Warning?NativeAdrenoPressureWarning:test==Urgent?NativeAdrenoPressureUrgent:
            test==Critical?NativeAdrenoPressureCritical:NativeAdrenoPressureNormal,test==Shortage);
        fixture.allocation_hook=[](unsigned options,size_t) {
            if(options&kIOMemoryPageable)return;
            ++attempts;
            if(mode==DuringBlocks)native_adreno_pressure.note(NativeAdrenoPressureWarning,false);
            if(mode==BeforeScatter && attempts>1) {
                fixture.allocation_fail_count=1;   /* the second run is the miss that ends the asking */
                if(attempts==2)native_adreno_pressure.note(NativeAdrenoPressureNormal,true);
            }
        };
        NativeAdrenoAbiBoAlloc request{bytes,16,test==Critical?uint32_t(NativeAdrenoBoAllocGpuPrivate):0u};
        NativeAdrenoAbiBoAllocReply reply{};
        CHECK(!q.client.allocBo(&request,&reply,&q.clock) && reply.handle);
        fixture.allocation_hook=nullptr;
        CHECK(attempts==(test==DuringBlocks?1u:test==BeforeScatter?2u:0u));
        auto *bo=q.client.memoryOf(reply.handle);
        CHECK(bo && !bo->chunked() && bo->parkable() && bo->purgeable() && bo->spanCount()==bytes/4096 &&
              native_adreno_chunk_live==live && native_adreno_ownership[0]==owned+bytes && budget.inUse()==bytes);
        q.client.reclaim(false);
        CHECK(bo->parked() && !budget.inUse() && native_adreno_ownership[0]==owned+bytes);
        NativeAdrenoAbiBoMap map{reply.handle,0x10000000,3,0,2,0};
        NativeAdrenoAbiBoMapReply mapped{};
        CHECK(!q.client.mapBo(&map,&mapped) && mapped.iova==map.iova && bo->parkable() && budget.inUse()==bytes &&
              !q.p.vm.auditTables() && native_adreno_chunk_live==live);
        CHECK(!q.free(q.client,reply.handle) && !budget.inUse() && !q.p.vm.objectCount() && !q.p.vm.auditTables() &&
              native_adreno_chunk_live==live && native_adreno_ownership[0]==owned && fixture.multi_live==views &&
              fixture.created-created==fixture.released-released && fixture.prepared-prepared==fixture.completed-completed &&
              fixture.task_references-refs==fixture.task_deallocates-puts);
        native_adreno_pressure.note(NativeAdrenoPressureNormal,false);
        native_adreno_pressure.tick([&](uint32_t level,bool shortage) {
            CHECK(level==NativeAdrenoPressureNormal && shortage==(test==Shortage || test==BeforeScatter));
            return kIOReturnSuccess;
        });
        CHECK(native_adreno_pressure.allowChunks());
    }
    CHECK(!q.client.releaseAll(&q.clock,0) && !q.peer.releaseAll(&q.clock,0) && !q.submit.detach());
    down(q.p);
    std::puts("PASS: pressure and wired shortage, mid-BO rollback, charged scattered park/resume and balanced BoFree");
}

/* The wrapper's reader stand-in: the record's bytes, every read counted (ABI 6 reads each byte of a SubmitJob record once). A read at or
 * past recordFailAt fails, as a descriptor read of unmapped caller pages does. */
static unsigned recordReads;
static uint64_t recordBytes,recordFailAt=UINT64_MAX;
static bool readRecord(void *context,uint64_t offset,void *target,size_t bytes)
{
    const auto &record=*static_cast<const std::vector<uint8_t> *>(context);
    ++recordReads;recordBytes+=bytes;
    if(offset+bytes>recordFailAt || offset>record.size() || bytes>record.size()-offset)return false;
    memcpy(target,record.data()+offset,bytes);
    return true;
}
static IOReturn prepareRecord(NativeAdrenoPinTable &table,const std::vector<uint8_t> &record,NativeAdrenoSubmit &submit,size_t limit)
{
    return table.prepare(record.size(),readRecord,const_cast<std::vector<uint8_t> *>(&record),submit,limit);
}
/* W-133: a caller that rewrites its pages while the kernel copies them (the descriptor names live user memory). after(n, record) runs
 * after the n-th read returned; every read's range is logged, so a test can prove each byte was read exactly once. */
struct RewrittenRecord {
    std::vector<uint8_t> *record;
    std::function<void(unsigned,std::vector<uint8_t> &)> after;
    std::vector<std::pair<uint64_t,size_t>> reads;
};
static bool readRewritten(void *context,uint64_t offset,void *target,size_t bytes)
{
    auto &source=*static_cast<RewrittenRecord *>(context);
    auto &record=*source.record;
    if(offset>record.size() || bytes>record.size()-offset)return false;
    memcpy(target,record.data()+offset,bytes);
    source.reads.emplace_back(offset,bytes);
    if(source.after)source.after(unsigned(source.reads.size()),record);
    return true;
}
static bool readEachByteOnce(const RewrittenRecord &source,uint64_t size)
{
    uint64_t at=0;
    for(const auto &[offset,bytes]:source.reads) {
        if(offset!=at)return false;
        at+=bytes;
    }
    return at==size;
}

static int pinTable()
{
    constexpr uint64_t base=UINT64_C(0x7d00000000), window=64*1024*1024, page=Pipeline::page;
    Pipeline q(base,window,NativeAdrenoClientMaxObjects,1024,1024*page);
    auto &client=q.client;
    struct RingTiming {
        std::chrono::steady_clock::time_point acquired;
        uint64_t max_ns=0;
        const NativeAdrenoMemory *watched=nullptr;
        uint32_t references=0;
    } ringTiming;
    const NativeAdrenoSubmitLocks locks{&ringTiming,
        [](void *cookie,NativeAdrenoSubmitLock which) {
            if(which!=NativeAdrenoSubmitLockRing)return;
            auto &timing=*static_cast<RingTiming *>(cookie);
            timing.acquired=std::chrono::steady_clock::now();
            if(timing.watched)timing.references=timing.watched->deviceReferences();
        },
        [](void *cookie,NativeAdrenoSubmitLock which) {
            if(which!=NativeAdrenoSubmitLockRing)return;
            auto &timing=*static_cast<RingTiming *>(cookie);
            if(timing.watched)CHECK(timing.references==timing.watched->deviceReferences());
            const auto held=std::chrono::steady_clock::now()-timing.acquired;
            timing.max_ns=std::max(timing.max_ns,uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(held).count()));
        }};
    CHECK(!q.submit.attachLocks(&locks));
    NativeAdrenoAbiParams params{};
    OK(!client.query(&params) && params.abi_version==NativeAdrenoAbiVersion &&
       ((params.flags&NativeAdrenoParamsPinLimitMask)>>NativeAdrenoParamsPinLimitShift)==NativeAdrenoAbiMaxPins);
    const uint64_t ib=q.make(client,base);
    std::vector<uint64_t> pins;
    for(size_t i=1;i<NativeAdrenoClientMaxObjects;++i)pins.push_back(q.make(client,base+i*page));
    pins.push_back(ib);   /* at the ceiling, the executable BO is also explicitly listed */
    auto makeWire=[](uint64_t command,uint64_t iova,const uint64_t *handles,size_t count) {
        NativeAdrenoSubmitCommands commands{};
        commands.buffer_count=1;
        commands.buffers[0]={command,iova,16};
        std::vector<uint8_t> wire(NativeAdrenoAbiSubmitJobBytes(1,0,uint32_t(count)));
        CHECK(NativeAdrenoEncodeSubmitJob(commands,handles,uint32_t(count),0,wire.data(),wire.size())==wire.size());
        return wire;
    };
    /* A header that claims count pins, the record carrying bytes of them (no encoder check). */
    auto claimWire=[](uint64_t command,uint64_t iova,uint32_t count,size_t bytes) {
        std::vector<uint8_t> wire(bytes);
        const NativeAdrenoAbiSubmitJob head{1,0,count,0,0,0,0,0};
        const NativeAdrenoAbiSubmitBuffer buffer{command,iova,16};
        memcpy(wire.data(),&head,sizeof head);
        if(bytes>=sizeof head+sizeof buffer)memcpy(wire.data()+sizeof head,&buffer,sizeof buffer);
        return wire;
    };
    auto send=[&](NativeAdrenoUserClient &who,const std::vector<uint8_t> &wire,NativeAdrenoPinTable &table,
                  NativeAdrenoAbiSubmitReply &reply) {
        return who.dispatch(NativeAdrenoMethodSubmitJob,wire.data(),wire.size(),&reply,sizeof reply,&q.clock,&table);
    };
    auto submitJob=[&](NativeAdrenoUserClient &who,const std::vector<uint8_t> &wire) {
        NativeAdrenoPinTable table;
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(!prepareRecord(table,wire,q.submit,who.capacity()) && !send(who,wire,table,reply) && reply.fence);
        ++q.pending;
        return Pipeline::Job{uint32_t(reply.fence)};
    };
    const auto finish=[&](const Pipeline::Job &job) {
        q.complete(job);
        CHECK(!q.submit.retireCompleted());
    };
    /* Zero pins: the header and the IB array, two reads, each byte once. */
    const auto countZero=makeWire(ib,base,nullptr,0);
    const auto beforeZero=recordReads;
    const auto beforeZeroBytes=recordBytes;
    finish(submitJob(client,countZero));
    OK(recordReads==beforeZero+2 && recordBytes-beforeZeroBytes==countZero.size());

    const auto refusedWire=[&](const std::vector<uint8_t> &wire,IOReturn status) {
        NativeAdrenoPinTable table;
        const auto wptr=q.written();
        OK(prepareRecord(table,wire,q.submit,client.capacity())==status && q.written()==wptr);
    };
    /* Counts the bytes do not match, or above the bounds, are refused on the header alone: one read. */
    const auto beforeCount=recordReads;
    refusedWire(claimWire(ib,base,UINT32_MAX,NativeAdrenoAbiSubmitJobBytes(1,0,0)),kIOReturnBadArgument);
    refusedWire(claimWire(ib,base,NativeAdrenoAbiMaxPins+1,NativeAdrenoAbiSubmitJobBytes(1,0,NativeAdrenoAbiMaxPins+1)),
        kIOReturnBadArgument);
    refusedWire(claimWire(ib,base,1,NativeAdrenoAbiSubmitJobBytes(1,0,0)),kIOReturnBadArgument);
    refusedWire(claimWire(ib,base,0,NativeAdrenoAbiSubmitJobBytes(1,0,1)),kIOReturnBadArgument);
    OK(recordReads==beforeCount+4);
    /* A record whose pin bytes cannot be read (the caller's pages gone under the descriptor) submits nothing. */
    {
        const auto wire=makeWire(ib,base,pins.data(),2);
        recordFailAt=wire.size()-1;
        refusedWire(wire,kIOReturnBadArgument);
        recordFailAt=UINT64_MAX;
    }
    for(unsigned fail:{1u,2u}) {
        io_data_fail_on_alloc=fail;
        refusedWire(makeWire(ib,base,pins.data(),450),kIOReturnNoMemory);
    }
    {
        uint64_t invalid=UINT64_MAX;
        const auto wire=makeWire(ib,base,&invalid,1);
        NativeAdrenoPinTable table;
        NativeAdrenoAbiSubmitReply reply{UINT64_MAX};
        const auto wptr=q.written();
        OK(!prepareRecord(table,wire,q.submit,client.capacity()) && send(client,wire,table,reply)==kIOReturnBadArgument &&
           reply.fence==UINT64_MAX && q.written()==wptr);
        /* During a free/remap race the snapshot can retain an old identity.
         * A freed handle stays invalid when its former backing is gone. */
        const uint64_t dead=pins[pins.size()-2];
        CHECK(!q.free(client,dead));
        const auto stale=makeWire(ib,base,&dead,1);
        NativeAdrenoPinTable staleTable;
        OK(!prepareRecord(staleTable,stale,q.submit,client.capacity()) && send(client,stale,staleTable,reply)==kIOReturnBadArgument);
        pins[pins.size()-2]=q.make(client,base+(pins.size()-1)*page);
    }
    /* Each live mapping already holds one device reference before any jobs. */
    const auto refs=[&](uint64_t handle) {return client.memoryOf(handle)->deviceReferences()-1;};
    /* W-133 (B), the transient charge's bound (NativeAdrenoABI.h: at most the distinct bytes of the BOs the job holds, IBs and pins):
     * Direct charges a pooled primary IB it leaves out of the pins (DirectRenderTransport.cpp finish_chunk), so a job whose only
     * transient is its IB must submit; one byte above what it holds, or a BO counted twice, is refused before the ring. */
    {
        const uint64_t ibBytes=client.memoryOf(ib)->bytes(),pinBytes=client.memoryOf(pins[0])->bytes();
        auto charged=[](uint64_t command,uint64_t iova,const uint64_t *handles,size_t count,uint64_t transient) {
            NativeAdrenoSubmitCommands commands{};
            commands.buffer_count=1;
            commands.buffers[0]={command,iova,16};
            std::vector<uint8_t> wire(NativeAdrenoAbiSubmitJobBytes(1,0,uint32_t(count)));
            CHECK(NativeAdrenoEncodeSubmitJob(commands,handles,uint32_t(count),transient,wire.data(),wire.size())==wire.size());
            return wire;
        };
        const auto refusedCharge=[&](const std::vector<uint8_t> &wire) {
            NativeAdrenoPinTable table;
            NativeAdrenoAbiSubmitReply reply{UINT64_MAX};
            const auto wptr=q.written();
            OK(!prepareRecord(table,wire,q.submit,client.capacity()) && send(client,wire,table,reply)==kIOReturnBadArgument &&
               reply.fence==UINT64_MAX && q.written()==wptr);
        };
        finish(submitJob(client,charged(ib,base,nullptr,0,ibBytes)));             /* the pooled IB is the whole charge */
        refusedCharge(charged(ib,base,nullptr,0,ibBytes+1));
        finish(submitJob(client,charged(ib,base,pins.data(),1,ibBytes+pinBytes)));  /* IB and one pin */
        refusedCharge(charged(ib,base,pins.data(),1,ibBytes+pinBytes+1));
        const uint64_t self[1]={ib};
        finish(submitJob(client,charged(ib,base,self,1,ibBytes)));                 /* the IB pinned as well: held once */
        refusedCharge(charged(ib,base,self,1,2*ibBytes));
    }
    /* W-133, the out-of-line sizes (a record of 4096 B and more travels out of line behind its 8-byte header): 4096 B (503 pins) and
     * 64 KiB (8183 pins) submit, each byte read once; 4097 B (a byte past what the counts say) and a length that claims fewer bytes
     * than the counts are refused on the header; the largest record the format describes (128 IBs, 60 accesses, 16384 pins:
     * 135632 B) is copied whole, each byte once. */
    {
        const auto at4096=makeWire(ib,base,pins.data(),503),at64k=makeWire(ib,base,pins.data(),8183);
        OK(at4096.size()==4096 && at64k.size()==65536);
        for(const auto *wire:{&at4096,&at64k}) {
            const auto before=recordBytes;
            finish(submitJob(client,*wire));
            OK(recordBytes-before==wire->size());
        }
        auto plusOne=at4096;
        plusOne.push_back(0);
        const auto reads=recordReads;
        refusedWire(plusOne,kIOReturnBadArgument);
        auto shortened=at64k;
        shortened.resize(shortened.size()-8);
        refusedWire(shortened,kIOReturnBadArgument);
        OK(recordReads==reads+2);
        NativeAdrenoSubmitCommands commands{};
        commands.buffer_count=NativeAdrenoAbiMaxBuffers;commands.access_count=NativeAdrenoAbiMaxAccesses;
        for(auto &buffer:commands.buffers)buffer={ib,base,16};
        for(unsigned i=0;i<NativeAdrenoAbiMaxAccesses;++i)commands.accesses[i]={pins[i],0,1u|NativeAdrenoAccessFlagRead,i};
        std::vector<uint8_t> largest(NativeAdrenoAbiMaxSubmitJobBytes);
        OK(NativeAdrenoEncodeSubmitJob(commands,pins.data(),NativeAdrenoAbiMaxPins,0,largest.data(),largest.size())==largest.size());
        RewrittenRecord source{&largest,{},{}};
        NativeAdrenoPinTable table;
        OK(!table.prepare(largest.size(),readRewritten,&source,q.submit,client.capacity()) && source.reads.size()==4 &&
           readEachByteOnce(source,largest.size()));
    }
    /* W-133, pages rewritten during the copy. (a) After the header was read, the caller raises its counts and poisons its pins: the copy
     * keeps the header it read (the size it fixed) and the pins as they were when each byte was read once, so the job holds the BOs of
     * the copy. (b) The pins are rewritten between the header read and the pin read: the copy holds the new handles, which are
     * validated as such (an unknown handle refuses the job with nothing on the ring). */
    {
        const uint64_t named[2]={pins[0],pins[1]};
        auto wire=makeWire(ib,base,named,2);
        const auto size=wire.size();
        RewrittenRecord source{&wire,[&](unsigned read,std::vector<uint8_t> &record) {
            if(read!=3)return;   /* after the header, the IB array and the pins */
            NativeAdrenoAbiSubmitJob head{};
            memcpy(&head,record.data(),sizeof head);
            head.pin_count=NativeAdrenoAbiMaxPins;
            memcpy(record.data(),&head,sizeof head);
            const uint64_t poison=UINT64_MAX;
            for(unsigned i=0;i<2;++i)memcpy(record.data()+size-16+8*i,&poison,sizeof poison);
        },{}};
        NativeAdrenoPinTable table;
        NativeAdrenoAbiSubmitReply reply{};
        OK(!table.prepare(size,readRewritten,&source,q.submit,client.capacity()) && readEachByteOnce(source,size));
        OK(!send(client,wire,table,reply) && reply.fence);
        ++q.pending;
        const Pipeline::Job job{uint32_t(reply.fence)};
        OK(refs(pins[0])==1 && refs(pins[1])==1);
        finish(job);
        OK(!refs(pins[0]) && !refs(pins[1]));

        auto rewired=makeWire(ib,base,named,2);
        RewrittenRecord between{&rewired,[&](unsigned read,std::vector<uint8_t> &record) {
            if(read!=1)return;   /* the header is in; the pins are not yet */
            const uint64_t unknown=UINT64_MAX-1;
            memcpy(record.data()+record.size()-8,&unknown,sizeof unknown);
        },{}};
        NativeAdrenoPinTable rewiredTable;
        reply={UINT64_MAX};
        const auto wptr=q.written();
        OK(!rewiredTable.prepare(rewired.size(),readRewritten,&between,q.submit,client.capacity()) &&
           send(client,rewired,rewiredTable,reply)==kIOReturnBadArgument && reply.fence==UINT64_MAX && q.written()==wptr);
    }
    {
        /* The snapshot, not the caller's bytes: a rewrite of the record between the retries changes nothing and nothing is read again. */
        const uint64_t source=pins[0];
        auto wire=makeWire(ib,base,&source,1);
        NativeAdrenoPinTable table;
        NativeAdrenoAbiSubmitReply reply{};
        const unsigned copies=recordReads;
        OK(!prepareRecord(table,wire,q.submit,client.capacity()) && recordReads==copies+3);
        CHECK(!q.submit.halt());
        OK(send(client,wire,table,reply)==NativeAdrenoSubmitRetry);
        const uint64_t poison=UINT64_MAX;
        std::thread writer([&] {memcpy(wire.data()+wire.size()-sizeof poison,&poison,sizeof poison);});
        writer.join();
        q.submit.resume();
        OK(!send(client,wire,table,reply) && reply.fence && recordReads==copies+3);
        std::thread afterSubmit([&] {memcpy(wire.data()+wire.size()-sizeof poison,&pins[1],sizeof poison);});
        afterSubmit.join();
        ++q.pending;
        const Pipeline::Job job{uint32_t(reply.fence)};
        OK(refs(pins[0])==1 && refs(pins[1])==0 && refs(ib)==1 && q.free(client,pins[0])==kIOReturnBusy);
        finish(job);
        OK(!refs(pins[0]) && !refs(ib));
    }
    {
        const uint64_t repeated[]={pins[0],pins[0],ib,pins[0]};
        const auto prior=q.submit.stats();
        const auto job=submitJob(client,makeWire(ib,base,repeated,4));
        OK(refs(pins[0])==1 && refs(ib)==1 && q.submit.stats().references_held-prior.references_held==2);
        finish(job);
        OK(q.submit.stats().references_retired-prior.references_retired==2);
    }
    // Warm a connection's snapshot and the job-table pool. Reuse both under
    // allocation failure, including after the previous job retired.
    {
        const auto wire=makeWire(ib,base,pins.data(),450);
        NativeAdrenoPinTable table;
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(!prepareRecord(table,wire,q.submit,client.capacity()));
        CHECK(!send(client,wire,table,reply));
        ++q.pending;
        finish({uint32_t(reply.fence)});
        io_data_fail_on_alloc=1;
        OK(!prepareRecord(table,wire,q.submit,client.capacity()) &&
           !send(client,wire,table,reply) && io_data_fail_on_alloc==1);
        io_data_fail_on_alloc=0;
        ++q.pending;
        finish({uint32_t(reply.fence)});
    }
    // The executable BO participates in every size below. Neither publishing
    // the job nor sweeping its fence should change its VM holds under Ring.
    ringTiming.watched=client.memoryOf(ib);
    uint32_t ringWords=0;
    for(uint32_t count:{10u,450u,500u,5000u,uint32_t(NativeAdrenoAbiMaxPins)}) {
        const auto wire=makeWire(ib,base,pins.data(),count);
        std::vector<uint64_t> times,ringTimes;
        for(unsigned run=0;run<51;++run) {
            const auto start=std::chrono::steady_clock::now();
            const auto at=q.written();
            ringTiming.max_ns=0;
            const auto job=submitJob(client,wire);
            const auto end=std::chrono::steady_clock::now();
            const uint32_t words=(q.written()-at)&(GpuRingBytes/4-1);
            if(!ringWords)ringWords=words;
            OK(words==ringWords && refs(pins[0])==1 && refs(ib)==1);
            if(run) {
                times.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(end-start).count());
                ringTimes.push_back(ringTiming.max_ns);
            }
            finish(job);
        }
        std::sort(times.begin(),times.end());
        std::sort(ringTimes.begin(),ringTimes.end());
        std::printf("pin-table %u entries: ring_words=%u host_submit_median_ns=%llu max_ns=%llu "
            "ring_lock_median_ns=%llu max_ns=%llu (50 samples)\n",
            count,ringWords,(unsigned long long)times[times.size()/2],(unsigned long long)times.back(),
            (unsigned long long)ringTimes[ringTimes.size()/2],(unsigned long long)ringTimes.back());
    }
    ringTiming.watched=nullptr;
    const auto peerBase=base+window;
    const auto peerIb=q.make(q.peer,peerBase);
    std::vector<uint64_t> peerPins;
    for(size_t i=1;i<=450;++i)peerPins.push_back(q.make(q.peer,peerBase+i*page));
    const auto prior=q.submit.stats();
    const auto culprit=submitJob(client,makeWire(ib,base,pins.data(),5000));
    const auto survivor=submitJob(q.peer,makeWire(peerIb,peerBase,peerPins.data(),peerPins.size()));
    q.gpu.hang_at=uint32_t(base>>8);
    q.gpu.run();
    NativeAdrenoSubmitRewind out;
    CHECK(!q.submit.halt() && !q.submit.rewind(true,&out));
    OK(out.culprit_fence==culprit.fence && out.culprit_context==client.context() && out.others==1 && !out.siblings);
    q.gpu.hang_at=0;
    q.gpu.recover();
    q.submit.resume();
    --q.pending;
    OK(refs(pins[0])==0 && q.peer.memoryOf(peerPins[0])->deviceReferences()==2);
    finish(survivor);
    OK(!q.submit.outstanding() && q.submit.stats().references_held-prior.references_held==5452 &&
       q.submit.stats().references_retired-prior.references_retired==5452);
    CHECK(!q.free(client,pins[0]) && !client.releaseAll(&q.clock,0) && !q.peer.releaseAll(&q.clock,0));
    CHECK(!q.submit.attachLocks(nullptr));
    down(q.p);
    std::printf("PASS: pin table, %u checks including buffer reuse, copy boundaries, replay, and exact retirement\n",checks);
    return 0;
}

#ifdef ADRENO830_MACOS
static void wideClientCapacity()
{
    const NativeAdrenoPlaceMap places(UINT64_C(1)<<48);
    const unsigned place=places.count()-1;   /* the last place there is; its peer in the first one above 2^39 */
    const NativeAdrenoClientWindow window=places.window(place),peerWindow=places.window(50);
    Pipeline q(window.start,window.bytes,NativeAdrenoClientMaxObjects);
    const uint64_t peerBase=peerWindow.start;
    CHECK(!q.client.setScope(place*NativeAdrenoAbiMaxQueues,window.start,window.bytes));
    CHECK(!q.peer.setScope(50*NativeAdrenoAbiMaxQueues,peerBase,peerWindow.bytes));
    CHECK(q.make(q.peer,peerBase));
    CHECK(q.client.capacity()==NativeAdrenoClientMaxObjects);
    for(size_t i=0;i<q.client.capacity();++i)
        CHECK(q.make(q.client,window.start+i*Pipeline::page));
    OK(q.client.liveObjects()==NativeAdrenoClientMaxObjects && q.p.vm.objectCount()==NativeAdrenoClientMaxObjects+1);
    const NativeAdrenoAbiBoAlloc request{Pipeline::page,12,0};
    NativeAdrenoAbiBoAllocReply reply{};
    OK(q.client.allocBo(&request,&reply,&q.clock)==kIOReturnNoResources && !reply.handle &&
       q.client.lastAllocRefusal().why==NativeAdrenoAllocWhyObjects);
    CHECK(!q.client.releaseAll(&q.clock,0) && !q.peer.releaseAll(&q.clock,0) && !q.submit.detach());
    down(q.p);
    std::puts("PASS: the 256 TiB paged VM maps 16,384 BOs in the last place's 40 GiB window alongside a peer above 2^39");
}
#endif

/* NativeAdrenoSubmit::retireRangeSince itself: the sweep in the same pass, the cut at the snapshot (a job at it counts, a job after
 * it does not) and only the asking client's own jobs of the range. */
static void retireSnapshot()
{
    Pipeline q(UINT64_C(0x7d00000000),Pipeline::page);
    const uint64_t base=UINT64_C(0x7d00000000),peerBase=base+Pipeline::span-Pipeline::page;
    const uint64_t own=q.make(q.client,base),other=q.make(q.peer,peerBase);
    const Pipeline::Job j1=q.job(q.client,own,base),p1=q.job(q.peer,other,peerBase),j2=q.job(q.client,own,base);
    const uint32_t range=NativeAdrenoAbiMaxQueues;
    bool blocked=true;uint64_t newest=1;
    OK(!q.submit.retireRangeSince(0,range,q.client.context(),0,&blocked,&newest) && blocked && newest==j2.fence);
    OK(!q.submit.retireRangeSince(0,range,q.client.context(),j2.fence,&blocked,&newest) && blocked);   /* a job at the snapshot */
    OK(!q.submit.retireRangeSince(0,range,q.client.context(),j1.fence,&blocked,&newest) && blocked);   /* and one before it */
    OK(!q.submit.retireRangeSince(0,range,q.peer.context(),0,&blocked,&newest) && blocked && newest==p1.fence);
    OK(q.submit.outstanding()==3);
    q.complete(j1);
    /* The sweep retired the older job: nothing of the client's at or before j1 is left (the newer one is reported, it never blocks). */
    OK(!q.submit.retireRangeSince(0,range,q.client.context(),j1.fence,&blocked,&newest) && !blocked && newest==j2.fence);
    OK(!q.submit.retireRangeSince(0,range,q.client.context(),0,&blocked,&newest) && blocked && newest==j2.fence);
    OK(q.submit.outstanding()==2);
    q.complete(p1);
    OK(!q.submit.retireRangeSince(0,range,q.peer.context(),0,&blocked,&newest) && !blocked && !newest);
    OK(!q.submit.retireRangeSince(0,range,q.client.context(),0,&blocked,&newest) && blocked && newest==j2.fence);
    q.complete(j2);
    OK(!q.submit.retireRangeSince(0,range,q.client.context(),0,&blocked,&newest) && !blocked && !newest && !q.submit.outstanding());
    /* Not attached: refused, and it says blocked (nothing is ever released on a refusal). */
    NativeAdrenoSubmit loose;
    OK(loose.retireRangeSince(0,range,0,0,&blocked,&newest)==kIOReturnNotReady && blocked && !newest);
    CHECK(!q.client.releaseAll(&q.clock,0) && !q.peer.releaseAll(&q.clock,0) && !q.submit.detach());
    down(q.p);
}

/* A refused park keeps no snapshot. A Volatile request is refused while any job of the window is in flight, whatever completed
 * before: a refused park leaves the object mapped and its user free to use it, so a later request could not be told from a retry
 * of this one, and a job submitted in between may still name it. The BO then goes through freeBo, which is bounded. */
static void purgeNeedsTheWindowIdle()
{
    Pipeline q(UINT64_C(0x7d10000000),4*Pipeline::page);
    const uint64_t base=UINT64_C(0x7d10000000),at=base+Pipeline::page;
    const uint64_t cmd=q.make(q.client,base),x=q.make(q.client,at);
    const Pipeline::Job first=q.job(q.client,cmd,base),second=q.job(q.client,cmd,base);
    uint32_t previous=0;
    OK(q.purge(x,NativeAdrenoPurgeableVolatile,&previous)==kIOReturnBusy && !previous && q.p.vm.pagedLeaf(at));
    q.complete(first);
    OK(q.purge(x,NativeAdrenoPurgeableVolatile,&previous)==kIOReturnBusy && !previous && q.p.vm.pagedLeaf(at));
    const Pipeline::Job third=q.job(q.client,cmd,base);   /* its user still owns the BO: this job may name it */
    q.complete(second);
    OK(q.purge(x,NativeAdrenoPurgeableVolatile,&previous)==kIOReturnBusy && q.p.vm.pagedLeaf(at));
    /* The free of the same BO is a request of its own: it waits for the jobs in flight at IT, the third one. */
    OK(q.free(q.client,x)==kIOReturnBusy && q.p.vm.pagedLeaf(at));
    q.complete(third);
    OK(q.free(q.client,x)==kIOReturnSuccess && !q.p.vm.pagedLeaf(at));
    /* The reclaim sweep keeps the idle rule too. */
    const uint64_t y=q.make(q.client,at);
    const Pipeline::Job fourth=q.job(q.client,cmd,base);
    q.client.reclaim(false);
    OK(q.p.vm.pagedLeaf(at));
    q.complete(fourth);
    q.client.reclaim(false);
    OK(!q.p.vm.pagedLeaf(at));
    OK(q.free(q.client,y)==kIOReturnSuccess);
    /* Nothing outstanding but a Submit in progress: a park waits too, its job may land first. */
    const uint64_t z=q.make(q.client,at);
    q.client.submitBegin();
    OK(q.purge(z,NativeAdrenoPurgeableVolatile,&previous)==kIOReturnBusy && q.p.vm.pagedLeaf(at));
    q.client.submitEnd();
    OK(!q.purge(z,NativeAdrenoPurgeableVolatile,&previous) && !q.p.vm.pagedLeaf(at));
    OK(q.free(q.client,z)==kIOReturnSuccess);
    CHECK(!q.client.releaseAll(&q.clock,0) && !q.peer.releaseAll(&q.clock,0) && !q.submit.detach());
    down(q.p);
}

/* A Submit in progress: the wrapper drops the connection's lock between two tries of a full ring, so the job it is about to land
 * began before a free that runs in between and may name the BO. No snapshot is taken until the Submit ended, so that job is in
 * the snapshot. */
static void freeDuringASubmission()
{
    Pipeline q(UINT64_C(0x7d20000000),4*Pipeline::page);
    const uint64_t base=UINT64_C(0x7d20000000),at=base+Pipeline::page;
    const uint64_t cmd=q.make(q.client,base),x=q.make(q.client,at);
    q.client.submitBegin();
    const Pipeline::Job a=q.job(q.client,cmd,base);
    OK(q.free(q.client,x)==kIOReturnBusy && q.p.vm.pagedLeaf(at));   /* work in flight and a Submit in progress: no snapshot yet */
    const Pipeline::Job b=q.job(q.client,cmd,base);                  /* it lands: it began before this free */
    q.client.submitEnd();
    OK(q.free(q.client,x)==kIOReturnBusy && q.p.vm.pagedLeaf(at));   /* its fence is in the snapshot now */
    q.complete(a);
    OK(q.free(q.client,x)==kIOReturnBusy && q.p.vm.pagedLeaf(at));   /* b still executes */
    q.complete(b);
    OK(q.free(q.client,x)==kIOReturnSuccess && !q.p.vm.pagedLeaf(at));
    /* Nothing outstanding and no Submit in progress: at once. Nothing outstanding but a Submit in progress: it waits. */
    const uint64_t y=q.make(q.client,at);
    OK(q.free(q.client,y)==kIOReturnSuccess && !q.p.vm.pagedLeaf(at));
    const uint64_t z=q.make(q.client,at);
    q.client.submitBegin();
    OK(q.free(q.client,z)==kIOReturnBusy && q.p.vm.pagedLeaf(at));
    const Pipeline::Job c=q.job(q.client,cmd,base);
    q.client.submitEnd();
    OK(q.free(q.client,z)==kIOReturnBusy && q.p.vm.pagedLeaf(at));
    q.complete(c);
    OK(q.free(q.client,z)==kIOReturnSuccess && !q.p.vm.pagedLeaf(at));
    CHECK(!q.client.releaseAll(&q.clock,0) && !q.peer.releaseAll(&q.clock,0) && !q.submit.detach());
    down(q.p);
}

static unsigned refusals,released;   /* of the three pipelines: Busy answers, BOs let go one snapshot later */
/* With a reply, the handle disappears immediately and reclaim can make
 * bounded progress under continuous load. A refused park, sweep or no-reply
 * free instead leaves a live handle and must include every intervening job. */
static void pipelinedRetirement()
{
    constexpr unsigned turns=1000;
    constexpr uint64_t page=Pipeline::page;
    for(unsigned kind=0;kind<3;++kind) {
        const uint64_t base=UINT64_C(0x7e00000000)+kind*(UINT64_C(1)<<30);
        Pipeline q(base,(2*turns+4)*page);
        const uint64_t cmd=q.make(q.client,base);
        /* One request of the turn's kind for the BO at iova: the answer the BO saw (a sweep: Busy while its mapping is still
         * there) and whether its mapping is still there. */
        const auto ask=[&](uint64_t handle,uint64_t iova,uint32_t *previous) -> IOReturn {
            if(kind==0)return q.free(q.client,handle);
            if(kind==1)return q.purge(handle,NativeAdrenoPurgeableVolatile,previous);
            q.client.reclaim(false);
            return q.p.vm.pagedLeaf(iova)?kIOReturnBusy:kIOReturnSuccess;
        };
        Pipeline::Job older=q.job(q.client,cmd,base);
        uint64_t victimAt=base+page,victim=q.make(q.client,victimAt);
        for(unsigned turn=0;turn<turns;++turn) {
            const Pipeline::Job newer=q.job(q.client,cmd,base);
            uint32_t previous=0;
            OK(q.pending==2 && ask(victim,victimAt,&previous)==kIOReturnBusy && q.p.vm.pagedLeaf(victimAt));
            q.complete(older);
            OK(ask(victim,victimAt,&previous)==kIOReturnBusy && q.p.vm.pagedLeaf(victimAt));
            const Pipeline::Job third=q.job(q.client,cmd,base);
            q.complete(newer);
            OK(q.pending==1 && ask(victim,victimAt,&previous)==kIOReturnBusy && q.p.vm.pagedLeaf(victimAt));
            refusals+=3;
            const NativeAdrenoAbiBoFree request{victim};
            NativeAdrenoAbiBoFreeReply reply{};
            OK(!q.client.freeBo(&request,&reply) && reply.sequence && !q.client.mapped(victim));
            const Pipeline::Job fourth=q.job(q.client,cmd,base);
            q.client.reclaimRetired();
            OK(q.p.vm.pagedLeaf(victimAt));
            q.complete(third);
            q.client.reclaimRetired();
            OK(q.pending==1 && !q.p.vm.pagedLeaf(victimAt));
            ++released;
            older=fourth;
            /* The next turn's BO, made after this turn's requests: the sweep of this turn never saw it. */
            victimAt=base+(2*turn+3)*page;
            victim=q.make(q.client,victimAt);
            OK(q.pending>=1 && q.client.liveObjects()==2 && q.p.vm.objectCount()<=2 && q.p.vm.mappedBytes()<=2*page);
        }
        q.complete(older);
        OK(ask(victim,victimAt,nullptr)==kIOReturnSuccess && !q.p.vm.pagedLeaf(victimAt));   /* nothing executing: at once, as before */
        if(kind)OK(q.free(q.client,victim)==kIOReturnSuccess);
        ++released;
        OK(q.pending==0 && q.client.liveObjects()==1);
        CHECK(!q.client.releaseAll(&q.clock,0) && !q.peer.releaseAll(&q.clock,0) && !q.submit.detach());
        down(q.p);
    }
    OK(refusals==9*turns && released==3*turns+3);
}

/* The desktop on the panel, from its own memory (native-adreno-display-lease), while its owner goes on drawing. One connection holds a
 * swapchain of three imported surfaces, an IB and the display's compressed copy (staging and product) in one window, as WindowServer
 * does. Every SubmitJob goes through the shell's retry loop on a clock its 1 ms sleeps advance; nothing ends the lease in that loop,
 * because the display worker holds it over the copy and until the next frame is on the panel. */
static unsigned leasedJobs;
static void panelKeepsWritersOnly()
{
    constexpr uint64_t base=UINT64_C(0x7e00000000),page=Pipeline::page,bytes=2*page;
    Pipeline q(base,64*page);
    auto &client=q.client;auto &vm=q.p.vm;
    void *task=reinterpret_cast<void *>(0x57);
    const uint64_t ib=q.make(client,base),staging=q.make(client,base+page),product=q.make(client,base+2*page);
    uint64_t desktop[3]{};
    IOMemoryDescriptor *surface[3]{};
    for(unsigned i=0;i<3;++i) {
        const uint64_t user=0x20000000+i*0x100000;
        NativeAdrenoAbiBoImport import{user,bytes,0};
        NativeAdrenoAbiBoAllocReply imported{};
        CHECK(!client.importBo(&import,task,&imported));
        NativeAdrenoAbiBoMap map{imported.handle,base+(8+4*i)*page,3,0,2,0};
        NativeAdrenoAbiBoMapReply mapped{};
        CHECK(!client.mapBo(&map,&mapped));
        desktop[i]=imported.handle;
        surface[i]=IOMemoryDescriptor::withAddressRange(user,bytes,kIODirectionInOut|kIOMemoryMapperNone,task);
        CHECK(surface[i] && !surface[i]->prepare());
        surface[i]->physical_base=client.memoryOf(desktop[i])->spans()[0].physical;
    }
    /* One job: what it reads and writes, each named in the pin table and, with a complete manifest, in the access list. */
    struct Use {uint64_t handle;uint32_t flags;};
    constexpr uint32_t reads=NativeAdrenoAccessFlagRead,writes=NativeAdrenoAccessFlagWrite;
    constexpr uint32_t complete=NativeAdrenoManifestFlagHasManifest|NativeAdrenoManifestFlagComplete;
    uint64_t us=0;
    const auto submit=[&](std::initializer_list<Use> uses,uint32_t manifest=complete,bool over=true) {
        NativeAdrenoSubmitCommands commands{};
        commands.buffer_count=1;commands.buffers[0]={ib,base,16};
        commands.manifest_flags=manifest;
        std::vector<uint64_t> pins;
        for(const Use &use:uses) {
            pins.push_back(use.handle);
            const auto pages=uint32_t(client.memoryOf(use.handle)->bytes()/page);
            commands.accesses[commands.access_count++]={use.handle,0,pages|use.flags,0};
        }
        std::vector<uint8_t> wire(NativeAdrenoAbiSubmitJobBytes(1,commands.access_count,uint32_t(pins.size())));
        CHECK(NativeAdrenoEncodeSubmitJob(commands,pins.data(),uint32_t(pins.size()),0,wire.data(),wire.size())==wire.size());
        NativeAdrenoPinTable table;
        CHECK(!prepareRecord(table,wire,q.submit,client.capacity()));
        ++leasedJobs;
        const IOReturn status=NativeAdrenoSubmitWithRetry([&](uint32_t *retry) {
            NativeAdrenoAbiSubmitReply reply{};
            const IOReturn tried=client.dispatch(NativeAdrenoMethodSubmitJob,wire.data(),wire.size(),&reply,sizeof reply,&q.clock,&table);
            *retry=client.retryFence();
            return tried;
        },[&](uint32_t,uint64_t) {us+=1000;},[&] {return us;});
        if(!status) {
            ++q.pending;
            if(over)q.complete({q.submit.line().lastSubmitted()});
            CHECK(!q.submit.retireCompleted());
        }
        return status;
    };
    const auto leaseRetries=[&] {
        NativeAdrenoSubmitRetryInfo info;q.submit.retryInfo(info);
        return info.reasons[NativeAdrenoRetryLease];
    };
    const auto show=[&](unsigned i) {
        NativeAdrenoMemory *memory=vm.beginDisplayLease(surface[i]);
        CHECK(memory==client.memoryOf(desktop[i]));
        return memory;
    };
    CHECK(!submit({{desktop[0],writes}}));
    NativeAdrenoMemory *shown=show(0);
    unsigned busy=0;
    for(unsigned frame=0;frame<120;++frame) {
        const unsigned next=(frame+1)%3;
        busy+=submit({{staging,reads},{product,writes}})==kIOReturnBusy;   /* the copy of the shown frame its lease is held for */
        busy+=submit({{desktop[frame%3],reads},{desktop[next],writes}})==kIOReturnBusy;   /* the next frame, over the shown one */
        busy+=!shown->displayLease().effective();   /* neither sent the panel back to an older picture */
        NativeAdrenoMemory *flipped=show(next);
        vm.endDisplayLease(shown);   /* off the panel at the next one's latch */
        shown=flipped;
    }
    if(busy || leaseRetries())
        std::fprintf(stderr,"a window with its frame on the panel: %u Busy or retired of 120 frames, %llu lease retries\n",busy,
                     (unsigned long long)leaseRetries());
    OK(!busy && !leaseRetries());
    /* A writer of the shown buffer still waits, whether its manifest says so or cannot tell, and goes once the display let go. */
    for(const uint32_t manifest:{complete,uint32_t(NativeAdrenoManifestFlagHasManifest)}) {
        const auto before=leaseRetries();
        const auto written=q.written();
        const uint32_t use=manifest==complete?writes:reads;
        OK(shown->displayLease().effective() && submit({{desktop[0],use}},manifest)==kIOReturnBusy);
        OK(leaseRetries()>before && q.written()==written && !shown->displayLease().effective());
        OK(shown->deviceReferences()==1);   /* the mapping's: a refused job leaves no hold */
        vm.endDisplayLease(shown);
        OK(!submit({{desktop[0],use}},manifest));
        shown=show(0);
    }
    vm.endDisplayLease(shown);
    /* The same drag with every next frame still on the GPU when this one gets its lease (W-203): it is no writer of it, and the one
     * that is drawn has a writer. */
    auto table=std::make_unique<NativeAdrenoSurfaceFenceTable>();
    auto *const saved=native_adreno_surface_fence_table;
    native_adreno_surface_fence_table=table.get();
    const auto writerOpen=[&](unsigned i) {
        uint64_t handle=0;
        NativeAdrenoMemory *memory=vm.beginDisplayLease(surface[i],nullptr,0,&handle);
        CHECK(memory && handle);
        vm.endDisplayLease(memory);
        NativeAdrenoSubmitGuard ring(&q.submit,NativeAdrenoSubmitLockRing);
        return q.submit.writerOpen(handle,memory->spans()[0].physical,table.get());
    };
    CHECK(!submit({{desktop[0],writes}}));
    for(unsigned frame=0;frame<12;++frame) {
        const unsigned now=frame%3,next=(frame+1)%3;
        OK(!submit({{desktop[now],reads},{desktop[next],writes}},complete,false));
        OK(!writerOpen(now) && writerOpen(next) && !writerOpen((frame+2)%3));
        q.complete({q.submit.line().lastSubmitted()});
        CHECK(!q.submit.retireCompleted());
        OK(!writerOpen(next));
    }
    native_adreno_surface_fence_table=saved;
    for(auto *memory:surface) {CHECK(!memory->complete());memory->release();}
    CHECK(!client.releaseAll(&q.clock,0) && !q.peer.releaseAll(&q.clock,0) && !q.submit.detach());
    down(q.p);
}

/* Every page of the desktop is compared once, not at every frame (W-203), and again as soon as anything the comparison spoke of may be
 * other: the memory's wiring, the mapping, the pages' owners. What a comparison refuses is not remembered. */
static void leaseKnowsItsPages()
{
    using F=pianodisplay::LeaseFailure;
    constexpr uint64_t base=UINT64_C(0x100000000);
    constexpr size_t pages=64,bytes=pages*4096;
    Paged p;
    CHECK(up(p,config())==kIOReturnSuccess);
    void *task=reinterpret_cast<void *>(0x57);
    NativeAdrenoMemory bo[3],alias;
    uint64_t handle[3]{},wired[3]{};
    IOMemoryDescriptor *surface[3]{};
    uint64_t preparation=100;
    for(unsigned i=0;i<3;++i) {
        CHECK(!bo[i].importTask(task,0x20000000+i*0x100000,bytes,40,bytes));
        CHECK(!p.vm.mapClient(&bo[i],base+i*bytes,3,0,2,&handle[i]));
        surface[i]=IOMemoryDescriptor::withAddressRange(0x40000000+i*0x100000,bytes,kIODirectionInOut|kIOMemoryMapperNone,task);
        CHECK(surface[i] && !surface[i]->prepare());
        surface[i]->physical_base=bo[i].spans()[0].physical;
        wired[i]=++preparation;
    }
    const auto known=[] {return native_adreno_lease_pages[0];};
    const auto compared=[] {return native_adreno_lease_pages[1];};
    /* A lease, and whether it looked at the pages. */
    const auto lease=[&](unsigned i,uint64_t value,bool looks) {
        const auto before=known(),after=compared();
        const auto calls=fixture.segment_calls;
        pianodisplay::LeaseDiagnostic why;
        CHECK(p.vm.beginDisplayLease(surface[i],&why,value)==&bo[i] && why.failure==F::none);
        CHECK(fixture.segment_calls-calls==(looks?1+pages:1));
        CHECK(known()-before==!looks && compared()-after==looks);
        p.vm.endDisplayLease(&bo[i]);
    };
    const auto refused=[&](unsigned i,uint64_t value,F reason) {
        pianodisplay::LeaseDiagnostic why;
        OK(!p.vm.beginDisplayLease(surface[i],&why,value) && why.failure==reason);
    };
    for(unsigned frame=0;frame<120;++frame)lease(frame%3,wired[frame%3],frame<3);
    for(unsigned frame=0;frame<6;++frame)lease(frame%3,0,true);   /* nothing stands for the wiring */
    lease(0,wired[0],false);
    /* Wired anew, on the same pages and on others: a value of its own both times. */
    wired[0]=++preparation;
    lease(0,wired[0],true);
    lease(0,wired[0],false);
    wired[0]=++preparation;
    fixture.wrong_import_page=pages-1;
    refused(0,wired[0],F::importPage);
    refused(0,wired[0],F::importPage);
    fixture.wrong_import_page=0;
    lease(0,wired[0],true);
    /* Mapped anew. */
    CHECK(!p.vm.unmap(handle[1]));
    refused(1,wired[1],F::firstUnmapped);
    CHECK(!p.vm.mapClient(&bo[1],base+bytes,3,0,2,&handle[1]));
    lease(1,wired[1],true);
    lease(1,wired[1],false);
    lease(2,wired[2],false);
    /* The last page alone becomes somebody else's too, then no longer. */
    const auto next=fixture.next_physical;
    fixture.next_physical=surface[2]->physical_base+2*(bytes-4096);
    CHECK(!alias.importTask(task,0x60000000,4096,40,4096));
    fixture.next_physical=next;
    uint64_t second=0;
    CHECK(!p.vm.mapClient(&alias,base+4*bytes,3,0,2,&second));
    refused(2,wired[2],F::pageAlias);
    refused(2,wired[2],F::pageAlias);
    CHECK(!p.vm.unmap(second));
    lease(2,wired[2],true);
    lease(2,wired[2],false);
    /* The BO's own state and the length are asked at every lease. */
    surface[2]->bytes=bytes-4096;
    refused(2,wired[2],F::importLength);
    surface[2]->bytes=bytes;
    bo[2].quarantine();
    refused(2,wired[2],F::importQuarantined);
    for(auto *memory:surface) {CHECK(!memory->complete());memory->release();}
    scrap();
}

/* W-663: the desktop is mirrored, by the driver's own import of the surface's descriptor that the GPU only reads. It comes while the
 * frame is on the panel, stays between two frames, and the panel goes on showing the desktop from its own memory. Any other second
 * mapping ends that, as before. */
static void mirroredDesktop()
{
    using F=pianodisplay::LeaseFailure;
    constexpr uint64_t base=UINT64_C(0x100000000);
    constexpr size_t pages=64,bytes=pages*4096;
    const unsigned coherence=NativeAdrenoVm::coherence();
    NativeAdrenoVm::setCoherence(NativeAdrenoCoherenceCached);
    Paged p;
    CHECK(up(p,config())==kIOReturnSuccess);
    void *task=reinterpret_cast<void *>(0x57);
    NativeAdrenoMemory desktop,mirror,written,foreign;
    uint64_t h=0,m=0,x=0;
    CHECK(!desktop.importTask(task,0x20000000,bytes,40,bytes) && !p.vm.mapClient(&desktop,base,3,0,2,&h));
    IOMemoryDescriptor *surface=IOMemoryDescriptor::withAddressRange(0x40000000,bytes,kIODirectionInOut|kIOMemoryMapperNone,task);
    CHECK(surface && !surface->prepare());
    surface->physical_base=desktop.spans()[0].physical;
    const auto lease=[&](uint64_t wired) {
        pianodisplay::LeaseDiagnostic why;
        NativeAdrenoMemory *const memory=p.vm.beginDisplayLease(surface,&why,wired);
        CHECK(!memory || memory==&desktop);
        return why.failure;
    };
    const auto compared=[] {return native_adreno_lease_pages[1];};
    CHECK(mirror.importDescriptor(surface,bytes-4096,40)==kIOReturnBadArgument && mirror.importDescriptor(nullptr,bytes,40)==kIOReturnBadArgument);
    CHECK(surface->references()==1 && surface->wires()==1);
    fixture.prepare_fail=true;
    CHECK(mirror.importDescriptor(surface,bytes,40)==kIOReturnIOError && surface->references()==1 && !mirror.backed());
    fixture.prepare_fail=false;
    CHECK(!mirror.importDescriptor(surface,bytes,40) && mirror.ownImport()==surface && !mirror.readOnly() && !mirror.parkable());
    CHECK(surface->references()==2 && surface->wires()==2 && mirror.spans()[0].physical==desktop.spans()[0].physical);
    OK(lease(7)==F::none);
    OK(!p.vm.mapClient(&mirror,base+bytes,1,0,2,&m) && desktop.displayLease().effective());   /* made over the shown frame */
    p.vm.endDisplayLease(&desktop);
    const auto before=compared();
    for(unsigned frame=0;frame<8;++frame) {
        OK(lease(7)==F::none);
        p.vm.endDisplayLease(&desktop);
    }
    OK(compared()==before+1);   /* the pages are looked at once more, not at every frame */
    OK(lease(7)==F::none);
    /* A second mapping the GPU could write, the driver's or a program's, still waits for the display and keeps the next frame from it. */
    CHECK(!written.importDescriptor(surface,bytes,40));
    OK(p.vm.mapClient(&written,base+2*bytes,3,0,2,&x)==kIOReturnBusy && !desktop.displayLease().effective());
    p.vm.endDisplayLease(&desktop);
    OK(!p.vm.mapClient(&written,base+2*bytes,3,0,2,&x) && lease(7)==F::firstAlias);
    OK(!p.vm.unmap(m) && lease(7)==F::firstAlias);   /* nor is it the reader */
    OK(!p.vm.mapClient(&mirror,base+bytes,1,0,2,&m) && !p.vm.unmap(x) && !written.release() && lease(7)==F::none);
    p.vm.endDisplayLease(&desktop);
    const auto next=fixture.next_physical;
    fixture.next_physical=surface->physical_base+2*(bytes-4096);   /* the last page alone is a program's too */
    CHECK(!foreign.importTask(task,0x60000000,4096,40,4096));
    fixture.next_physical=next;
    OK(!p.vm.mapClient(&foreign,base+3*bytes,1,0,2,&x) && lease(7)==F::pageAlias);
    OK(!p.vm.unmap(m) && lease(7)==F::pageAlias);
    OK(!p.vm.unmap(x) && !foreign.release() && lease(7)==F::none);
    OK(!p.vm.mapClient(&mirror,base+bytes,1,0,2,&m) && !p.vm.unmap(m));   /* and it goes while the frame is shown */
    p.vm.endDisplayLease(&desktop);
    /* Nobody draws into it any more: the mirror's mapping is not one to show. */
    OK(!p.vm.mapClient(&mirror,base+bytes,1,0,2,&m) && !p.vm.unmap(h) && lease(7)==F::mappingWritable);
    CHECK(!p.vm.unmap(m) && !mirror.release() && !mirror.ownImport() && surface->references()==1 && surface->wires()==1);
    fixture.write_protected_imports=true;   /* a program's read-only surface can be mirrored from */
    CHECK(!mirror.importDescriptor(surface,bytes,40) && mirror.readOnly() && !mirror.release());
    fixture.write_protected_imports=false;
    CHECK(!desktop.release() && !surface->complete());
    surface->release();
    down(p);
    NativeAdrenoVm::setCoherence(coherence);
}

/* A table page whose publication fails poisons the VM (no later map, every reference kept). */
static void publishFailure()
{
    Paged p;
    CHECK(up(p,config())==kIOReturnSuccess);
    NativeAdrenoMemory bo;
    CHECK(!bo.allocateUser(4096,40,4096,true));
    uint64_t h=0;
    fixture.cache_fail_call=fixture.cache_calls+1;
    OK(clientMap(p.vm,&bo,UINT64_C(0x100000000),3,&h,true)==kIOReturnIOError && p.vm.poisoned() && bo.deviceReferences()==1 &&
       bo.quarantined());
    fixture.cache_fail_call=0;
    OK(p.vm.detach()==kIOReturnBusy && p.vm.releasePaged()==kIOReturnBusy);
    scrap();
}

/* ---- the gpu-paged0c H-on peak (console.out:48282-48300) ------------------------------------------------------------------------- */
static const char *const kPeak=
    " 0:WindowServer 1463/3584M pk2500 4731o 1:iconservicesag 21/2048M pk21 39o 2:iconservicesag 119/1024M pk1024 1398o"
    " 4:NotificationCe 1/1024M pk1 3o 5:Finder 1/1024M pk1 3o 6:loginwindow 1/1024M pk1 3o 7:CursorUIViewSe 1/1024M pk1 3o"
    " 8:avconferenced 1/1024M pk1 3o 9:KeyboardSetupA 25/1024M pk25 27o 10:TextInputMenuA 1/1024M pk1 3o"
    " 11:MenuBarAgent 1/1024M pk1 3o 12:ControlCenter 22/1024M pk26 61o 13:Siri_AI 89/1024M pk1013 83o"
    " 14:WallpaperAeria 1/1024M pk1 3o 15:VTDecoderXPCSe 94/1024M pk192 22o 16:TextInputSwitc 1/1024M pk1 3o"
    " 17:com.apple.dock 53/1024M pk63 244o 18:metal-hold 29/1024M 14o 19:metal-hold 29/1024M 14o 20:metal-hold 29/1024M 14o"
    " 21:metal-hold 29/1024M 14o 22:metal-hold 29/1024M 14o 23:metal-hold 29/1024M 14o 24:metal-hold 29/1024M 14o"
    " 25:metal-hold 29/1024M 14o 26:metal-hold 29/1024M 14o 27:metal-hold 29/1024M 14o 28:metal-hold 29/1024M 14o"
    " 29:metal-hold 29/1024M 14o 30:metal-hold 29/1024M 14o 31:metal-hold 29/1024M 14o 32:metal-hold 29/1024M 14o"
    " 33:metal-hold 29/1024M 14o 34:metal-hold 29/1024M 14o 35:metal-hold 29/1024M 14o 36:metal-hold 29/1024M 14o"
    " 37:metal-hold 29/1024M 14o 38:metal-hold 29/1024M 14o 39:metal-hold 29/1024M 14o 40:metal-hold 29/1024M 14o"
    " 41:metal-hold 29/1024M 14o 42:metal-hold 29/1024M 14o 43:metal-hold 29/1024M 14o 44:metal-hold 29/1024M 14o"
    " 45:metal-hold 29/1024M 14o 46:metal-hold 29/1024M 14o 47:metal-hold 29/1024M 14o 48:metal-hold 709/1024M 34o"
    " 49:Preview 155/1024M 52o 50:com.apple.appk 1/1024M 3o 51:Photos 1/1024M 3o 52:com.apple.appk 1/1024M 3o"
    " 53:Safari 1/1024M 3o 54:Maps 370/1024M 475o";
/* gpu va/sizes (the same window): per class count/MiB: <1M, 1-16M, 16-64M, 64M+, imports */
struct Sizes {unsigned slot;unsigned n[5],mib[5];};
static const Sizes kSizes[4]={{0,{4437,12,31,0,251},{234,83,864,0,284}},{48,{10,2,22,0,0},{1,8,700,0,0}},
                              {49,{37,5,0,0,10},{1,24,0,0,131}},{54,{445,6,13,0,11},{11,32,286,0,42}}};
struct Bo {NativeAdrenoMemory memory;uint64_t handle=0;unsigned slot=0;};
static unsigned replay(bool full)
{
    struct Client {unsigned slot,mib,objects;};
    std::vector<Client> clients;
    for(const char *c=kPeak;(c=strchr(c,':'));) {
        const char *s=c;while(s>kPeak && s[-1]>='0' && s[-1]<='9')--s;
        Client k{};k.slot=unsigned(atoi(s));
        const char *m=strchr(c,' ');k.mib=unsigned(atoi(m+1));
        const char *o=strchr(m+1,'o');const char *os=o;while(os[-1]>='0' && os[-1]<='9')--os;k.objects=unsigned(atoi(os));
        clients.push_back(k);c=o;
    }
    CHECK(clients.size()==54);
    unsigned objects=0,mib=0;for(const auto &k:clients) {objects+=k.objects;mib+=k.mib;}
    CHECK(objects==7625 && mib==4003);
    const unsigned scale=full?1:16;
    /* every object's size: the class mean of its size line, else the client's mean; rounded up to 4 KiB; imports apart */
    struct Plan {unsigned slot;uint64_t bytes;bool import;};
    std::vector<Plan> plan;
    for(const auto &k:clients) {
        const Sizes *z=nullptr;for(const auto &q:kSizes)if(q.slot==k.slot)z=&q;
        auto add=[&](unsigned n,uint64_t bytes,bool imp) {
            bytes=(bytes/scale+4095)&~uint64_t(4095);if(!bytes)bytes=4096;
            for(unsigned i=0;i<n;++i)plan.push_back({k.slot,bytes,imp});
        };
        if(z)for(unsigned c=0;c<5;++c) {if(z->n[c])add(z->n[c],(uint64_t(z->mib[c])<<20)/z->n[c],c==4);}
        else add(k.objects,(uint64_t(k.mib)<<20)/k.objects,false);
    }
    CHECK(plan.size()==7625);
    /* interleave the clients as they allocate (round robin over the plan in slot order) */
    std::vector<Plan> order;order.reserve(plan.size());
    {
        std::vector<std::vector<Plan>> by(64);for(const auto &q:plan)by[q.slot].push_back(q);
        for(size_t round=0;order.size()<plan.size();++round)for(auto &v:by)if(round<v.size())order.push_back(v[round]);
    }
    Paged p;
    fixture.mode=ScatterUnlessContiguous;
    CHECK(up(p,config())==kIOReturnSuccess);
    /* the six kernel buffers (contiguous) */
    static const uint64_t kIova[6]={0x100000,0x180000,0x200000,0x300000,0x301000,0x302000};
    static const size_t kBytes[6]={0x1C000,0x7000,0x8000,0x1000,0x1000,0x1000};
    static const unsigned kPerm[6]={5,5,9,11,11,11};
    std::vector<NativeAdrenoMemory> kernel(6);
    std::vector<uint64_t> kh(6);
    for(unsigned i=0;i<6;++i) {
        fixture.mode=Contiguous;
        CHECK(!kernel[i].allocate(kBytes[i],40,true,kBytes[i]));
        CHECK(!p.vm.map(&kernel[i],0,kIova[i],kPerm[i],0,2,&kh[i]));
    }
    fixture.mode=ScatterUnlessContiguous;
    /* windows: WindowServer 3.5 GiB at 0x20000000, every other slot 1 GiB from 4 GiB; a 16 KiB-aligned bump per window */
    auto base=[](unsigned slot) {return slot?UINT64_C(0x100000000)+uint64_t(slot-1)*(UINT64_C(1)<<30):UINT64_C(0x20000000);};
    std::vector<uint64_t> next(64);for(unsigned s=0;s<64;++s)next[s]=base(s);
    std::vector<Bo> bos(order.size()+2+256);
    size_t used=0,refusals=0;
    uint64_t mapUs=0,pages=0;
    const uint64_t t0=nowUs();
    auto mapOne=[&](unsigned slot,uint64_t bytes,bool import,uint8_t *why)->IOReturn {
        Bo &b=bos[used];
        IOReturn status=import?b.memory.importTask(reinterpret_cast<void *>(uintptr_t(2+slot)),UINT64_C(0x100000000)+uint64_t(used)*0x1000000,
                                                   size_t(bytes),40,size_t(bytes)):
                               b.memory.allocateUser(size_t(bytes),40,size_t(bytes),true);
        CHECK(!status);
        const uint64_t at=next[slot];
        const uint64_t began=nowUs();
        status=clientMap(p.vm,&b.memory,at,import?ArmSmmu4KRead:3,&b.handle,slot==0,why);
        mapUs+=nowUs()-began;
        if(!status) {next[slot]=(at+bytes+0x3FFF)&~uint64_t(0x3FFF);b.slot=slot;pages+=bytes/4096;++used;}
        else CHECK(!b.memory.release());
        return status;
    };
    for(const auto &q:order)if(mapOne(q.slot,q.bytes,q.import,nullptr))++refusals;
    const uint64_t t1=nowUs();
    NativeAdrenoVmPagedStats peak=stats(p.vm);
    const size_t peakRecords=p.vm.spanCount();
    /* the Metal image check (pid 6356, slot 55): its 96 MiB scattered BO, then the 187 MiB retry */
    const uint64_t big1=(UINT64_C(96)<<20)/scale,big2=(UINT64_C(187)<<20)/scale;
    size_t micRefused=0;
    if(mapOne(55,big1,false,nullptr))++micRefused;
    if(mapOne(55,big2,false,nullptr))++micRefused;
    NativeAdrenoVmPagedStats top=stats(p.vm);
    ArmSmmu4KPagedAuditResult audit{};
    const uint64_t a0=nowUs();
    const IOReturn audited=p.vm.auditTables(&audit);
    const uint64_t auditUs=nowUs()-a0;
    /* everything unmapped (the TLB plans), then the tick's trims */
    model.tlbival.clear();
    const unsigned asid0=model.tlbiasid;
    const uint64_t u0=nowUs();
    for(size_t i=0;i<used;++i)CHECK(!p.vm.unmap(bos[i].handle));
    const uint64_t unmapUs=nowUs()-u0;
    const NativeAdrenoVmPagedStats unmapped=stats(p.vm);
    size_t trims=0,retired=0,r=0;
    const uint64_t r0=nowUs();
    while(!p.vm.trimTables(&r) && (r || stats(p.vm).trim_pending)) {++trims;retired+=r;}
    const uint64_t trimUs=nowUs()-r0;
    const unsigned trimAsids=unsigned(model.tlbiasid-asid0-unsigned(stats(p.vm).unmap_asid-top.unmap_asid));
    const NativeAdrenoVmPagedStats end=stats(p.vm);
    for(size_t i=0;i<used;++i)CHECK(!bos[i].memory.release());
    for(unsigned i=0;i<6;++i)CHECK(!p.vm.unmap(kh[i]) && !kernel[i].release());
    while(!p.vm.trimTables(&r) && (r || stats(p.vm).trim_pending)) {}
    std::printf("REPLAY %s (bytes 1/%u): %zu objects mapped of %zu, %zu refused; %zu records; %.0f MiB mapped (peak %.0f MiB); "
        "table pages %llu (peak %llu, %.1f MiB) in %llu chunks (%.1f MiB, %llu free); leaves %llu; map %.3f us/page (%zu us total, "
        "%.1f us/map); Metal image check 96 + 187 MiB: %zu refused; audit %s (%zu tables, %zu leaves, %llu us)\n",
        full?"full":"scaled",scale,size_t(order.size())-refusals,order.size(),refusals,peakRecords,double(peak.mapped)/1048576.0,
        double(top.mapped_peak)/1048576.0,(unsigned long long)top.table_pages,(unsigned long long)top.table_peak,top.table_peak*4096.0/1048576.0,
        (unsigned long long)top.chunks,top.chunk_pages*4096.0/1048576.0,(unsigned long long)top.free_pages,(unsigned long long)top.leaves,
        pages?double(mapUs)/double(pages):0.0,size_t(t1-t0),used?double(mapUs)/double(used):0.0,micRefused,audited?"FAILED":"ok",
        size_t(audit.tables),size_t(audit.leaves),(unsigned long long)auditUs);
    std::printf("REPLAY unmap all: %zu unmaps in %llu us; TLB plans: TLBIVAL %llu (%llu pages), TLBIASID %llu (+%u with the trims); "
        "%llu tables left empty, %zu trims retired %zu pages in %llu us; table pages %llu -> %llu\n",used,(unsigned long long)unmapUs,
        (unsigned long long)(unmapped.unmap_val-top.unmap_val),(unsigned long long)(unmapped.unmap_val_pages-top.unmap_val_pages),
        (unsigned long long)(unmapped.unmap_asid-top.unmap_asid),trimAsids,
        (unsigned long long)unmapped.kept_empty,trims,retired,(unsigned long long)trimUs,(unsigned long long)unmapped.table_pages,
        (unsigned long long)end.table_pages);
    CHECK(!refusals && !micRefused && !audited && peakRecords==7631 && !top.refused_tables);
    CHECK(!p.vm.poisoned() && end.table_pages<=8 && model.violations==0 && model.aborts==0);
    down(p);
    fixture.mode=Contiguous;
    return unsigned(order.size()+2);
}

int main(int argc,char **argv)
{
    if(argc==2 && !strcmp(argv[1],"--pin-table"))return pinTable();
    const bool full=argc>1 && !strcmp(argv[1],"--replay");
    if(full) {replay(true);return 0;}
#ifdef ADRENO830_MACOS
    windowEdges();
    wideClientCapacity();
#endif
    image();
    importPreflight();
    multiAliasBucket();
    transactions();
    mapNoTlb();
    reserveCommit();
    capFreeAdmission();
    connectionResidency();
    parkSyncFailure();
    chunkedHintRuns();
    blockMapping();
    pressureFallback();
    failedRunSearches();largeClientBuffers();
    trimBudget();
    trimOrder();
    publishFailure();
    retireSnapshot();
    purgeNeedsTheWindowIdle();
    freeDuringASubmission();
    pipelinedRetirement();
    panelKeepsWritersOnly();
    leaseKnowsItsPages();mirroredDesktop();
    const unsigned replayed=replay(false);
    std::printf("PASS: paged GPU VM (GPU-PAGED P1): %u checks: the paged root encodes the live pool's image but TTBR0; leaves from each BO's "
        "spans, no SMMU register per map, one record per mapping (findAddress, handleAt, locate, holes); unmaps never unlink a table "
        "(TLBIVAL <= 512 pages, else TLBIASID); the tick's trim: one TLBIASID + TLBSYNC, pages freed only after it; reserve-then-"
        "commit refusals (table cap, a list that cannot grow), 8 GiB of cap-free admission; a failed "
        "sync or publish poisons and keeps every page; bounded indirect retirement: retireRangeSince's snapshot cut, a refused park keeps "
        "no snapshot (a Volatile request still needs the window idle, its BO going through the free), no snapshot while a Submit of the "
        "connection is in progress either (the job it lands began before the free), then a connection "
        "that never goes idle frees an unlisted BO one snapshot later 1000 turns each as a free, as a purge and as a reclaim sweep "
        "(%u refusals, %u released, 2 live objects, never a release while a job of the snapshot was in flight); a scanned-out "
        "buffer holds back the jobs that may write it and no other of its window (%u jobs); replay of the "
        "gpu-paged0c H-on peak at 1/16 bytes: %u objects, 0 refused\n",
        checks,refusals,released,leasedJobs,replayed);
    return 0;
}
