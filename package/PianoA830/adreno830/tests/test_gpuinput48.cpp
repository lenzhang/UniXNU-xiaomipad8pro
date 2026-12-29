/* SPDX-License-Identifier: MIT */
/* UniXNU-piano (2026-12-23, W-091; gpu/va512's test of 2026-12-10 before it): the paged GPU context over the model of the
 * hypervisor-emulated SM8750 GPU SMMU (tests/A830SmmuModel.h) opens the whole stage-1 input the SMMU reports (IDR2.UBS: 32/36/40/42/44/48
 * bits), nothing chosen here: 48 bits on SM8750, a level-0 root, T0SZ 16. Leaves in the windows either side of 2^39 and in the last place
 * land where the address says. Without paged mode the 2, 4 and 16 GiB tables stay what they were and nothing else is an aperture.
 * host-test: A830Smmu.cpp NativeAdrenoSmmuContext.cpp NativeAdrenoGmuContext.cpp NativeAdrenoGpuContext.cpp NativeAdrenoVm.cpp NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp */
#include "XnuMemoryFixture.h"
#include "A830SmmuModel.h"
#include "NativeAdrenoGpuContext.h"
#include "A830Regs.h"
#include "ArmSmmu4KPaged.h"
#include "NativeAdrenoPlaces.h"
#include <cstdio>
#include <cstdlib>
#include <vector>
#define CHECK(x) do {++checks;if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
static unsigned checks;
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *state) {CHECK(state);*state={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{CHECK(mapping && bytes && op<=NativeAdrenoInvalidate);return kIOReturnSuccess;}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool) {return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || op>NativeAdrenoInvalidate)std::abort();
    return kIOReturnSuccess;
}

static A830SmmuModel model;

/* The kit: a 39-bit input starts at level 1 with all 512 root entries, 40 bits at level 0 with 2 of them, 48 bits with all 512. */
struct Pool {
    static constexpr uint64_t Base=0xF00000000ull;
    alignas(4096) uint64_t page[4][512];
    unsigned used=0;
};
static int poolAllocate(void *c,uint64_t *pa,volatile uint64_t **cpu)
{
    auto *p=static_cast<Pool *>(c);
    if(p->used>=4)return 1;
    *pa=Pool::Base+uint64_t(p->used)*4096;*cpu=p->page[p->used++];
    return 0;
}
static void poolRelease(void *,uint64_t,volatile uint64_t *) {}
static volatile uint64_t *poolCpu(void *c,uint64_t pa)
{
    auto *p=static_cast<Pool *>(c);
    return pa>=Pool::Base && pa<Pool::Base+uint64_t(p->used)*4096?p->page[(pa-Pool::Base)/4096]:nullptr;
}
static int poolPublish(void *,volatile uint64_t *,size_t bytes) {return bytes==4096?0:1;}
static void kitStartLevels()
{
    static Pool pool;
    const struct {unsigned bits,level,entries;} rows[]={{38,1,256},{39,1,512},{40,0,2},{42,0,8},{44,0,32},{48,0,512}};
    for(const auto &row:rows) {
        pool.used=0;
        ArmSmmu4KPagedSpace space{};
        const ArmSmmu4KPagedConfig config={row.bits,36,0,0};
        const ArmSmmu4KPagedPages pages={&pool,poolAllocate,poolRelease,poolCpu,poolPublish,nullptr,nullptr};
        CHECK(ArmSmmu4KPagedInit(&space,&config,&pages)==ArmSmmu4KSuccess);
        CHECK(space.start_level==row.level && space.root_entries==row.entries);
        CHECK(ArmSmmu4KPagedTeardown(&space)==ArmSmmu4KSuccess);
    }
}

static NativeAdrenoGpuContext *gpu;
#ifdef ADRENO830_MACOS
/* A client's BO at the edges of WindowServer's window, of the first and last places below 2^39, the first above it and the last there is. */
static void leaves()
{
    const NativeAdrenoPlaceMap places(gpu->apertureBytes());
    CHECK(places.count()==6552);
    NativeAdrenoVm *vm=gpu->vm();
    NativeAdrenoMemory bo;
    constexpr uint64_t bytes=0x4000;
    CHECK(vm && vm->paged() && !bo.allocateUser(bytes,36,bytes,true) && bo.spanCount()==1);
    const uint64_t physical=bo.spans()[0].physical;
    CHECK(!vm->auditTables());
    std::vector<uint64_t> handles;
    std::vector<uint64_t> addresses;
    for(unsigned place:{0u,1u,NativeAdrenoPlaceMap::LowPlaces,NativeAdrenoPlaceMap::LowPlaces+1,NativeAdrenoPlaceMap::LowPlaces+2,places.count()-1})
        for(bool top:{false,true}) {
            const NativeAdrenoClientWindow w=places.window(place);
            const uint64_t at=top?w.start+w.bytes-bytes:w.start;
            uint64_t handle=0;
            CHECK(vm->mapClient(&bo,at,ArmSmmu4KRead|ArmSmmu4KWrite,1,3,&handle)==kIOReturnSuccess && handle);
            handles.push_back(handle);addresses.push_back(at);
        }
    for(size_t i=0;i<addresses.size();++i)
        for(uint64_t page=0;page<bytes;page+=4096) {
            CHECK((vm->pagedLeaf(addresses[i]+page)&UINT64_C(0x0000fffffffff000))==physical+page);
            CHECK(vm->handleAt(addresses[i]+page)==handles[i]);
        }
    /* an address above 2^39 is not its low bits */
    CHECK(!vm->pagedLeaf(places.window(46).start&((UINT64_C(1)<<39)-1)) && !vm->pagedLeaf(places.windowsEnd()));
    uint64_t refused=0;
    CHECK(vm->map(&bo,0,UINT64_C(1)<<48,3,0,2,&refused)!=kIOReturnSuccess && !refused);   /* past the input */
    CHECK(!vm->auditTables());
    for(size_t i=0;i<handles.size();++i)CHECK(vm->unmap(handles[i])==kIOReturnSuccess && !vm->pagedLeaf(addresses[i]));
    CHECK(!vm->auditTables() && !vm->trimTables() && !vm->auditTables() && !vm->poisoned() && !bo.release());
}
#endif
/* The flat table's alias sort scratch, 1<<19 entries: a paged context has the per-page index and must not hold it. */
static constexpr size_t AliasScratchBytes=(size_t(1)<<19)*4;
/* One GPU context over a fresh model: the input it opens, the aperture and the TCR written. */
struct Built {IOReturn status;uint64_t aperture;unsigned input_bits;uint32_t tcr,table_pages;bool paged;unsigned scratch;};
static Built build(uint32_t aperture_gib,bool paged,unsigned ubs_code=5,void (*use)()=nullptr)
{
    model.boot(400+aperture_gib+(paged?1:0)+ubs_code,0x2,false);
    Adreno830Status status{};
    A830SmmuHostPlatform host;
    A830Smmu smmu;
    CHECK(smmu.init(A830SmmuBoardConfig(model,host,&status))==kIOReturnSuccess && smmu.survey(nullptr)==kIOReturnSuccess);
    CHECK(smmu.clearGlobalFault()==kIOReturnSuccess && smmu.resetBank(0)==kIOReturnSuccess);
    NativeAdrenoSmmuProgrammer programmer=*smmu.programmer();
    CHECK(programmer.id2==0x5511);
    programmer.id2=(programmer.id2&~0xF00u)|(ubs_code<<8);   /* IDR2.UBS: 0 32 bits, 1 36, 2 40, 3 42, 4 44, 5 48 */
    delete gpu;
    gpu=new NativeAdrenoGpuContext;
    NativeAdrenoGmuContextReport report;
    NativeAdrenoGpuContextConfig config{&programmer,0,1,smmu.gpuStream().slot,smmu.lpacStream().slot,0,1,0,aperture_gib,paged};
    Built built{};
    const unsigned scratch=fixture.metadata_requests[AliasScratchBytes];
    built.status=gpu->bringUp(config,nullptr,&report);
    built.aperture=gpu->apertureBytes();built.input_bits=gpu->inputBits();built.paged=gpu->paged();built.table_pages=report.table_pages;
    built.scratch=fixture.metadata_requests[AliasScratchBytes]-scratch;
    built.tcr=model.at(A830SmmuModel::cb(0)+0x30);
    if(!built.status)CHECK(gpu->ready() && gpu->vm());
    if(use)use();   /* the SMMU object behind the context lives to here */
    return built;
}
int main()
{
    CHECK(adreno830_annibale());   /* the default profile: T0SZ 25 up to 39 bits, the image's own above */
    kitStartLevels();
    constexpr uint64_t gib=UINT64_C(1)<<30;
    /* Paged: what the SMMU reports, whatever aperture is asked for. */
#ifdef ADRENO830_MACOS
    const Built wide=build(16,true,5,leaves);
#else
    const Built wide=build(16,true);
#endif
    CHECK(wide.status==kIOReturnSuccess && wide.paged && wide.aperture==UINT64_C(1)<<48 && wide.input_bits==48 && wide.tcr==0x00803510u &&
          wide.table_pages<16+4*8 && !wide.scratch);   /* four records, each seven or eight tables of 2 MiB */
    CHECK(build(0,true).aperture==wide.aperture && build(512,true).aperture==wide.aperture);
    const struct {unsigned code,bits;uint32_t tcr;} inputs[]={{0,32,0x00803519u},{1,36,0x00803519u},{2,40,0x00803518u},{3,42,0x00803516u},
                                                              {4,44,0x00803514u},{5,48,0x00803510u}};
    for(const auto &row:inputs) {
        const Built b=build(16,true,row.code);
        CHECK(b.status==kIOReturnSuccess && b.paged && b.input_bits==row.bits && b.aperture==UINT64_C(1)<<row.bits && b.tcr==row.tcr && !b.scratch);
    }
    /* Without paged mode: the preallocated 2, 4 and 16 GiB tables, 16 GiB on a 32-bit input the 4 GiB one; nothing else. */
    const struct {uint32_t gib;unsigned code;uint64_t aperture;unsigned bits;uint32_t pages;} flat[]={
        {2,5,2*gib,32,1027},{4,5,4*gib,32,2053},{16,5,16*gib,34,8209},{16,0,4*gib,32,2053}};
    for(const auto &row:flat) {
        const Built b=build(row.gib,false,row.code);
        CHECK(b.status==kIOReturnSuccess && !b.paged && b.aperture==row.aperture && b.input_bits==row.bits && b.table_pages==row.pages &&
              b.tcr==0x00803519u && b.scratch==1);
    }
    for(uint32_t none:{0u,8u,64u,128u,256u,512u,1024u})CHECK(build(none,false).status==kIOReturnBadArgument);
    delete gpu;gpu=nullptr;
    std::printf("PASS: the GPU SMMU's whole input: a paged context opens what IDR2.UBS reports (48 bits on SM8750, a level-0 root, T0SZ 16; "
                "40/42/44 too; T0SZ 25 up to 39 bits), leaves at the places' edges either side of 2^39 and in the last one; unpaged 2, 4 and "
                "16 GiB as before and no other aperture (%u checks)\n",checks);
    return 0;
}
